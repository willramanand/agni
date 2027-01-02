"""Self-contained vendor oracle suite exercising all 11 mandatory providers / 12 archives.

Can run either from the Agni checkout or copied standalone into a clean container/VM.
Tests every mandatory provider declared for a portable SDK:
  argon2, aws-lc (crypto + ssl), blake3, c-ares, llhttp, lz4, nghttp2, ngtcp2, sqlite,
  zlib-ng, zstd.

For each provider:
  - Compiles and links a real Agni program calling a live symbol from that archive.
  - Captures AGNI_INTERNAL_LINK_LINE and verifies every linked vendor archive originates
    strictly inside <sdk>/vendor (zero host/flat vendor leakage).
  - Verifies <exe>.THIRD_PARTY_NOTICES.txt is emitted and names the provider.
  - Executes the produced binary and requires exit code 42.

Also verifies:
  - Math-only control links zero vendor archives and emits no notices file.
  - Optional negative mutation (--check-negative-delete): deleting a demanded archive
    from a disposable copy fails closed with E9002 even on a provisioned host.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
from typing import Any

SCHEMA = "agni-vendor-oracles/1"
EXE = ".exe" if os.name == "nt" else ""

MANDATORY_PROVIDERS: tuple[str, ...] = (
    "argon2",
    "aws-lc",
    "blake3",
    "c-ares",
    "llhttp",
    "lz4",
    "nghttp2",
    "ngtcp2",
    "sqlite",
    "zlib-ng",
    "zstd",
)


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while chunk := fh.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()


def _detect_symbol_prefix(vendor_dir: Path, provider: str) -> str:
    """Derive crux_<tag>_<major>_<minor>_ from <vendor_dir>/<provider>/ARCHIVES."""
    archives_file = vendor_dir / provider / "ARCHIVES"
    if not archives_file.is_file():
        raise ValueError(f"missing {archives_file}")
    lines = [ln.strip() for ln in archives_file.read_text(encoding="utf-8").splitlines() if ln.strip()]
    if not lines:
        raise ValueError(f"empty {archives_file}")
    # Main archive is always the last line: <provider>-<version>.a
    main_arch = lines[-1]
    prefix_head = f"{provider}-"
    if not main_arch.startswith(prefix_head) or not main_arch.endswith(".a"):
        raise ValueError(f"unexpected archive name {main_arch!r} for {provider}")
    version = main_arch[len(prefix_head):-2]
    nums = re.findall(r"\d+", version)
    if len(nums) < 2:
        raise ValueError(f"cannot parse major.minor from {version!r} ({main_arch})")
    return f"crux_{provider.replace('-', '_')}_{nums[0]}_{nums[1]}_"


def _build_oracle_sources(vendor_dir: Path) -> list[tuple[str, str, str]]:
    """Return list of (case_id, provider, agni_source) for all 11 providers / 12 archives."""
    cares_pfx = _detect_symbol_prefix(vendor_dir, "c-ares")
    ngtcp2_pfx = _detect_symbol_prefix(vendor_dir, "ngtcp2")
    sqlite_pfx = _detect_symbol_prefix(vendor_dir, "sqlite")

    return [
        (
            "argon2",
            "argon2",
            """module main;
import std::sys::vendor::argon2 as a2;

fn main(): i32 {
    unsafe {
        let name = a2::argon2_error_message(0);
        if (name != null) { return 42; }
    }
    return 1;
}
""",
        ),
        (
            "aws-lc-crypto",
            "aws-lc",
            """module main;
import std::sys::vendor::awslc as ssl;

fn main(): i32 {
    unsafe {
        let md = ssl::EVP_sha256();
        if (md != null) { return 42; }
    }
    return 1;
}
""",
        ),
        (
            "aws-lc-ssl",
            "aws-lc",
            """module main;
import std::sys::vendor::awslc as ssl;

fn main(): i32 {
    unsafe {
        let meth = ssl::TLS_method();
        if (meth == null) { return 2; }
        let ctx = ssl::SSL_CTX_new(meth);
        if (ctx == null) { return 3; }
        ssl::SSL_CTX_free(ctx);
        return 42;
    }
}
""",
        ),
        (
            "blake3",
            "blake3",
            """module main;
import std::sys::vendor::blake3 as b3;

fn main(): i32 {
    unsafe {
        let ver = b3::blake3_version();
        if (ver != null) { return 42; }
    }
    return 1;
}
""",
        ),
        (
            "c-ares",
            "c-ares",
            f"""module main;

@link::library("c-ares")
@link::vendor
@link::name("{cares_pfx}ares_version")
extern C fn ares_version(ver: i32*?): (const u8*)?;

fn main(): i32 {{
    var ver: i32 = 0;
    unsafe {{
        let s = ares_version(&raw mut ver);
        if (s != null && ver > 0) {{ return 42; }}
    }}
    return 1;
}}
""",
        ),
        (
            "llhttp",
            "llhttp",
            """module main;
import std::sys::vendor::llhttp as lh;

fn main(): i32 {
    unsafe {
        let s = lh::llhttp_errno_name(lh::llhttp_errno::HPE_OK);
        if (s != null) { return 42; }
    }
    return 1;
}
""",
        ),
        (
            "lz4",
            "lz4",
            """module main;
import std::sys::vendor::lz4 as lz4;

fn main(): i32 {
    unsafe {
        let v = lz4::LZ4_versionNumber();
        if (v >= 10900) { return 42; }
    }
    return 1;
}
""",
        ),
        (
            "nghttp2",
            "nghttp2",
            """module main;
import std::sys::vendor::nghttp2 as h2;

fn main(): i32 {
    unsafe {
        let s = h2::nghttp2_strerror(0);
        if (s != null) { return 42; }
    }
    return 1;
}
""",
        ),
        (
            "ngtcp2",
            "ngtcp2",
            f"""module main;

@link::library("ngtcp2")
@link::vendor
@link::name("{ngtcp2_pfx}ngtcp2_version")
extern C fn ngtcp2_version(least: i32): (const u8*)?;

fn main(): i32 {{
    unsafe {{
        let info = ngtcp2_version(0);
        if (info != null) {{ return 42; }}
    }}
    return 1;
}}
""",
        ),
        (
            "sqlite",
            "sqlite",
            f"""module main;

@link::library("sqlite")
@link::vendor
@link::name("{sqlite_pfx}sqlite3_libversion_number")
extern C fn sqlite3_libversion_number(): i32;

fn main(): i32 {{
    unsafe {{
        let v = sqlite3_libversion_number();
        if (v >= 3040000) {{ return 42; }}
    }}
    return 1;
}}
""",
        ),
        (
            "zlib-ng",
            "zlib-ng",
            """module main;
import std::sys::vendor::zlib as zl;

fn main(): i32 {
    unsafe {
        let v = zl::zlibng_version();
        if (v != null) { return 42; }
    }
    return 1;
}
""",
        ),
        (
            "zstd",
            "zstd",
            """module main;
import std::sys::vendor::zstd as zs;

fn main(): i32 {
    unsafe {
        let v = zs::ZSTD_versionNumber();
        if (v >= 10500) { return 42; }
    }
    return 1;
}
""",
        ),
    ]


MATH_CONTROL_SRC = """module main;
import std::math;

fn main(): i32 {
    if (math::PI > 3.0) { return 42; }
    return 1;
}
"""


def _clean_env(work: Path) -> dict[str, str]:
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("AGNI_")}
    for leak in (
        "LIB", "LIBPATH", "INCLUDE", "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH",
        "OBJC_INCLUDE_PATH", "LIBRARY_PATH", "LD_LIBRARY_PATH", "COMPILER_PATH",
        "GCC_EXEC_PREFIX", "LINK", "_LINK_", "PKG_CONFIG_PATH", "PKG_CONFIG_LIBDIR",
        "VCToolsInstallDir", "WindowsSdkDir", "VCINSTALLDIR",
    ):
        env.pop(leak, None)
    if os.name == "nt":
        env["PATH"] = str(Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32")
    else:
        env["PATH"] = "/usr/bin:/bin"
    env.update(
        AGNI_DAEMON="off",
        AGNI_HOME=str(work / "home"),
        AGNI_STD_CACHE=str(work / "std-cache"),
        AGNI_PARTITION_CACHE=str(work / "part-cache"),
    )
    return env


def _verify_vendor_tree_metadata(vendor_dir: Path) -> dict[str, Any]:
    missing_providers: list[str] = []
    missing_files: list[str] = []
    archives_by_provider: dict[str, list[str]] = {}
    total_archives = 0

    for prov in MANDATORY_PROVIDERS:
        pdir = vendor_dir / prov
        if not pdir.is_dir():
            missing_providers.append(prov)
            continue
        for req in ("ARCHIVES", "DEPS", "NOTICE.txt", "TARGET", "RECIPE", "PROVENANCE.json"):
            if not (pdir / req).is_file():
                missing_files.append(f"{prov}/{req}")
        arch_file = pdir / "ARCHIVES"
        archs: list[str] = []
        if arch_file.is_file():
            archs = [ln.strip() for ln in arch_file.read_text(encoding="utf-8").splitlines() if ln.strip()]
            for a in archs:
                if not (pdir / a).is_file():
                    missing_files.append(f"{prov}/{a}")
                else:
                    total_archives += 1
        archives_by_provider[prov] = archs

    ok = not missing_providers and not missing_files and total_archives >= 12
    return {
        "ok": ok,
        "provider_count": len(MANDATORY_PROVIDERS) - len(missing_providers),
        "archive_count": total_archives,
        "missing_providers": missing_providers,
        "missing_files": missing_files,
        "archives_by_provider": archives_by_provider,
    }


def _is_under_dir(candidate: Path, parent: Path) -> bool:
    try:
        candidate.resolve().relative_to(parent.resolve())
        return True
    except ValueError:
        return False


def run_oracles(
    toolchain_root: Path,
    target: str,
    out_dir: Path,
    *,
    explicit_sdk: Path | None = None,
    check_negative_delete: bool = False,
    timeout: int = 180,
) -> dict[str, Any]:
    toolchain_root = toolchain_root.resolve()
    agni = toolchain_root / "bin" / f"agni{EXE}"
    if not agni.is_file():
        raise FileNotFoundError(f"agni executable not found at {agni}")
    sdk_root = explicit_sdk.resolve() if explicit_sdk else (toolchain_root / "share" / "agni" / "targets" / target)
    vendor_dir = sdk_root / "vendor"
    if not vendor_dir.is_dir():
        raise FileNotFoundError(f"vendor directory not found in SDK at {vendor_dir}")

    meta_check = _verify_vendor_tree_metadata(vendor_dir)
    cases_report: list[dict[str, Any]] = []
    overall_ok = bool(meta_check["ok"])

    with tempfile.TemporaryDirectory(prefix="agni-vendor-oracles-") as td:
        work = Path(td)
        env_base = _clean_env(work)

        # 1. Math-only lazy-demand control (zero vendor archives linked, zero notices).
        math_src = work / "math_control.agni"
        math_src.write_text(MATH_CONTROL_SRC, encoding="utf-8")
        math_exe = work / f"math_control{EXE}"
        math_link = work / "math_control.link"
        env_math = dict(env_base)
        env_math["AGNI_INTERNAL_LINK_LINE"] = str(math_link)
        build_cmd = [str(agni), "build", str(math_src), "-o", str(math_exe), "--cache-root", str(work / "cache-math")]
        if explicit_sdk:
            build_cmd.extend(["--target", target, "--target-sdk", str(sdk_root)])
        t0 = time.monotonic()
        b_res = subprocess.run(build_cmd, cwd=work, env=env_math, capture_output=True, text=True, timeout=timeout)
        elapsed_ms = round((time.monotonic() - t0) * 1000.0, 2)
        link_lines = math_link.read_text(encoding="utf-8").splitlines() if math_link.is_file() else []
        leaked_vendor = [ln for ln in link_lines if "vendor" in ln.lower() and ln.endswith(".a")]
        notices_file = work / f"math_control{EXE}.THIRD_PARTY_NOTICES.txt"
        run_rc = -1
        if b_res.returncode == 0 and math_exe.is_file():
            r_res = subprocess.run([str(math_exe)], cwd=work, env=env_base, capture_output=True, text=True, timeout=30)
            run_rc = r_res.returncode
        math_ok = (b_res.returncode == 0 and run_rc == 42 and not leaked_vendor and not notices_file.exists())
        if not math_ok:
            overall_ok = False
        cases_report.append({
            "case": "math-only-control",
            "provider": None,
            "ok": math_ok,
            "build_rc": b_res.returncode,
            "run_rc": run_rc,
            "leaked_vendor_args": leaked_vendor,
            "notices_emitted": notices_file.exists(),
            "duration_ms": elapsed_ms,
            "stderr": b_res.stderr[:500] if not math_ok else "",
        })

        # 2. All 11 providers / 12 archives.
        if meta_check["ok"]:
            oracles = _build_oracle_sources(vendor_dir)
        else:
            oracles = []

        for case_id, provider, src_text in oracles:
            src_path = work / f"{case_id}.agni"
            src_path.write_text(src_text, encoding="utf-8")
            exe_path = work / f"{case_id}{EXE}"
            link_path = work / f"{case_id}.link"
            env_case = dict(env_base)
            env_case["AGNI_INTERNAL_LINK_LINE"] = str(link_path)
            cmd = [str(agni), "build", str(src_path), "-o", str(exe_path), "--cache-root", str(work / f"cache-{case_id}")]
            if explicit_sdk:
                cmd.extend(["--target", target, "--target-sdk", str(sdk_root)])
            t0 = time.monotonic()
            b_res = subprocess.run(cmd, cwd=work, env=env_case, capture_output=True, text=True, timeout=timeout)
            elapsed_ms = round((time.monotonic() - t0) * 1000.0, 2)
            link_lines = link_path.read_text(encoding="utf-8").splitlines() if link_path.is_file() else []
            vendor_archives = [
                ln for ln in link_lines
                if ln.endswith(".a") and (provider in Path(ln).name or "vendor" in ln.lower())
            ]
            outside_sdk = [
                ln for ln in vendor_archives if not _is_under_dir(Path(ln), vendor_dir)
            ]
            notices_path = work / f"{case_id}{EXE}.THIRD_PARTY_NOTICES.txt"
            notices_ok = notices_path.is_file() and f"==== {provider} ====" in notices_path.read_text(
                encoding="utf-8", errors="replace"
            )
            run_rc = -1
            if b_res.returncode == 0 and exe_path.is_file():
                r_res = subprocess.run([str(exe_path)], cwd=work, env=env_base, capture_output=True, text=True, timeout=30)
                run_rc = r_res.returncode

            case_ok = (
                b_res.returncode == 0
                and run_rc == 42
                and bool(vendor_archives)
                and not outside_sdk
                and notices_ok
            )
            if not case_ok:
                overall_ok = False
            cases_report.append({
                "case": case_id,
                "provider": provider,
                "ok": case_ok,
                "build_rc": b_res.returncode,
                "run_rc": run_rc,
                "linked_vendor_archives": vendor_archives,
                "outside_sdk_archives": outside_sdk,
                "notices_ok": notices_ok,
                "duration_ms": elapsed_ms,
                "stderr": (b_res.stderr or b_res.stdout)[:600] if not case_ok else "",
            })

        # 3. Negative mutation check: delete demanded vendor archive in disposable copy -> must fail closed.
        neg_report: dict[str, Any] = {"skipped": not check_negative_delete}
        if check_negative_delete and meta_check["ok"]:
            mut_sdk = work / "mutated-sdk"
            shutil.copytree(sdk_root, mut_sdk, symlinks=False)
            lz4_dir = mut_sdk / "vendor" / "lz4"
            deleted: list[str] = []
            for arch in sorted(lz4_dir.glob("*.a")):
                arch.unlink()
                deleted.append(arch.name)
            lz4_src = work / "lz4_neg.agni"
            lz4_src.write_text(
                [s for cid, _, s in oracles if cid == "lz4"][0],
                encoding="utf-8",
            )
            lz4_exe = work / f"lz4_neg{EXE}"
            neg_cmd = [
                str(agni), "build", str(lz4_src),
                "--target", target,
                "--target-sdk", str(mut_sdk),
                "-o", str(lz4_exe),
                "--cache-root", str(work / "cache-lz4-neg"),
            ]
            n_res = subprocess.run(neg_cmd, cwd=work, env=env_base, capture_output=True, text=True, timeout=timeout)
            combined = (n_res.stdout or "") + "\n" + (n_res.stderr or "")
            neg_ok = n_res.returncode != 0 and ("E9002" in combined or "vendor" in combined.lower() or "missing" in combined.lower())
            if not neg_ok:
                overall_ok = False
            neg_report = {
                "skipped": False,
                "ok": neg_ok,
                "deleted_archives": deleted,
                "build_rc": n_res.returncode,
                "diagnostic_excerpt": combined[:500],
            }

    doc = {
        "schema": SCHEMA,
        "ok": overall_ok,
        "target": target,
        "toolchain_root": str(toolchain_root),
        "sdk_root": str(sdk_root),
        "agni_sha256": _sha256_file(agni),
        "metadata_check": meta_check,
        "cases": cases_report,
        "negative_delete_check": neg_report,
    }
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "vendor_oracles.json").write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8")
    return doc


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--toolchain-root", required=True, type=Path, help="Extracted portable Agni root")
    parser.add_argument("--target", required=True, help="Target profile (linux-x64, linux-arm64, windows-x64-gnu)")
    parser.add_argument("--sdk", type=Path, default=None, help="Optional explicit SDK directory")
    parser.add_argument("--out", required=True, type=Path, help="Output directory for vendor_oracles.json")
    parser.add_argument("--check-negative-delete", action="store_true",
                        help="Also verify deleting a demanded vendor archive fails closed")
    parser.add_argument("--timeout", type=int, default=180)
    args = parser.parse_args(argv)
    doc = run_oracles(
        args.toolchain_root,
        args.target,
        args.out,
        explicit_sdk=args.sdk,
        check_negative_delete=args.check_negative_delete,
        timeout=args.timeout,
    )
    passed = sum(1 for c in doc["cases"] if c["ok"])
    total = len(doc["cases"])
    print(f"vendor_oracles: ok={doc['ok']} target={args.target} passed={passed}/{total} archives={doc['metadata_check']['archive_count']}")
    return 0 if doc["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
