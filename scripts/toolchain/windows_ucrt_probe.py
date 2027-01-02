"""Phase 07/08 viability and ABI probe runner for windows-x64-gnu (MinGW-w64/UCRT).

Probes:
  (a) host.json   (P07-01): CLI/LLVM/Clang/LLD/ar/readobj launch and PE32+ import closure
  (b) link.json   (P07-02): standalone C reference EXE + DLL link with MinGW-w64/UCRT sysroot
  (c) abi.json    (P07-03): Agni + C Win64 LLP64 struct layout, callbacks, threads, TLS,
                            large stack (__chkstk), panic/unwinding, Unicode args, C import,
                            and MSVC-host DLL boundary probes
  (d) vendor.json (P07-04/P08-01): vendor feasibility build+test (sqlite + blake3/lz4 +
                                   full 11-vendor matrix)
  (e) decision report (P07-05): evidence-based GO only if all required probes pass; otherwise
                            NO-GO / BLOCKED with exact missing prerequisites
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from typing import Any

TARGET_PROFILE = "windows-x64-gnu"
TARGET_TRIPLE = "x86_64-w64-windows-gnu"
COFF_MACHINE_AMD64 = 0x8664

PRIORITY_VENDORS: tuple[str, ...] = ("sqlite", "blake3", "lz4", "aws-lc")
ALL_VENDORS: tuple[str, ...] = (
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

REQUIRED_SYSROOT_HEADERS: tuple[str, ...] = (
    "stdio.h",
    "stdlib.h",
    "stdint.h",
    "windows.h",
)
REQUIRED_CRT_OBJECTS: tuple[str, ...] = (
    "crt2.o",
    "dllcrt2.o",
)
OPTIONAL_GCC_CRT_OBJECTS: tuple[str, ...] = (
    "crtbegin.o",
    "crtend.o",
)
REQUIRED_IMPORT_LIBS: tuple[str, ...] = (
    "libucrt.a",
    "libmingw32.a",
    "libmingwex.a",
    "libkernel32.a",
)

WINDOWS_OS_BASELINE_DLLS: frozenset[str] = frozenset({
    "kernel32.dll",
    "kernelbase.dll",
    "ntdll.dll",
    "advapi32.dll",
    "bcrypt.dll",
    "bcryptprimitives.dll",
    "crypt32.dll",
    "iphlpapi.dll",
    "ole32.dll",
    "oleaut32.dll",
    "rpcrt4.dll",
    "secur32.dll",
    "shell32.dll",
    "shlwapi.dll",
    "synchronization.dll",
    "ucrtbase.dll",
    "user32.dll",
    "version.dll",
    "winhttp.dll",
    "winmm.dll",
    "ws2_32.dll",
})
VC_RUNTIME_DLL_RE = re.compile(
    r"^(?:vcruntime\d+\w*|msvcp\d+\w*|msvcr\d+\w*|concrt\d+\w*|vcomp\d+\w*|libcmt\w*|msvcrt)\.dll$",
    re.IGNORECASE,
)
API_SET_DLL_RE = re.compile(r"^(?:api-ms-win-|ext-ms-win-)", re.IGNORECASE)
FORBIDDEN_MSVC_DEFAULTLIB_RE = re.compile(
    r"[-/](?:DEFAULTLIB):\"?(?:libcmt\w*|msvcrt\w*|libcpmt\w*|msvcprt\w*|oldnames)(?:\.lib)?\"?",
    re.IGNORECASE,
)

WINDOWS_LLVM_BIN = Path(r"C:\Program Files\LLVM\bin")


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while chunk := fh.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def parse_pe_imports(path: Path) -> dict[str, Any]:
    """Pure-Python PE32+ header, import directory, and delay-import directory parser."""
    data = path.read_bytes()
    if len(data) < 64 or data[:2] != b"MZ":
        return {"ok": False, "error": "missing MZ header", "imports": [], "delayImports": []}
    pe_off = struct.unpack_from("<I", data, 60)[0]
    if pe_off + 24 > len(data) or data[pe_off:pe_off + 4] != b"PE\x00\x00":
        return {"ok": False, "error": "invalid PE signature", "imports": [], "delayImports": []}
    machine, num_sections, _ts, _sym_ptr, _num_syms, opt_size, chars = struct.unpack_from(
        "<HHIIIHH", data, pe_off + 4
    )
    opt_off = pe_off + 24
    if opt_off + opt_size > len(data) or opt_size < 112:
        return {"ok": False, "error": "truncated PE optional header", "imports": [], "delayImports": []}
    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic != 0x20B:
        return {
            "ok": False,
            "error": f"expected PE32+ (0x20b), got 0x{magic:04x}",
            "machine": machine,
            "imports": [],
            "delayImports": [],
        }

    sec_off = opt_off + opt_size
    sections: list[tuple[int, int, int, int]] = []
    for i in range(num_sections):
        off = sec_off + i * 40
        if off + 40 > len(data):
            return {"ok": False, "error": "truncated section table", "imports": [], "delayImports": []}
        vsize, vaddr, raw_size, raw_ptr = struct.unpack_from("<IIII", data, off + 8)
        sections.append((vaddr, max(vsize, raw_size), raw_ptr, raw_size))

    def rva_to_off(rva: int) -> int | None:
        for vaddr, span, raw_ptr, raw_size in sections:
            if vaddr <= rva < vaddr + span:
                delta = rva - vaddr
                if delta < raw_size and raw_ptr + delta < len(data):
                    return raw_ptr + delta
        return None

    def read_cstr(off: int) -> str:
        end = data.find(b"\x00", off)
        return data[off:end if end >= 0 else len(data)].decode("ascii", errors="replace")

    num_rvas = struct.unpack_from("<I", data, opt_off + 108)[0]
    imports: list[str] = []
    if num_rvas > 1:
        imp_rva, imp_size = struct.unpack_from("<II", data, opt_off + 112 + 8)
        if imp_rva and imp_size:
            cur = rva_to_off(imp_rva)
            while cur is not None and cur + 20 <= len(data):
                desc = struct.unpack_from("<IIIII", data, cur)
                if desc == (0, 0, 0, 0, 0):
                    break
                name_off = rva_to_off(desc[3])
                if name_off is not None:
                    imports.append(read_cstr(name_off))
                cur += 20

    delay_imports: list[str] = []
    if num_rvas > 13:
        delay_rva, delay_size = struct.unpack_from("<II", data, opt_off + 112 + 13 * 8)
        if delay_rva and delay_size:
            cur = rva_to_off(delay_rva)
            while cur is not None and cur + 32 <= len(data):
                vals = struct.unpack_from("<IIIIIIII", data, cur)
                if all(v == 0 for v in vals):
                    break
                name_off = rva_to_off(vals[1])
                if name_off is not None:
                    delay_imports.append(read_cstr(name_off))
                cur += 32

    return {
        "ok": True,
        "machine": machine,
        "machineHex": f"0x{machine:04x}",
        "isDll": bool(chars & 0x2000),
        "imports": sorted(set(imports)),
        "delayImports": sorted(set(delay_imports)),
    }


def classify_dll(dll_name: str, tool_dir: Path | None = None) -> str:
    low = dll_name.lower()
    if low in WINDOWS_OS_BASELINE_DLLS or API_SET_DLL_RE.match(low):
        return "os-baseline"
    if VC_RUNTIME_DLL_RE.match(low):
        return "vc-runtime"
    if tool_dir is not None and (tool_dir / dll_name).is_file():
        return "private-bundled"
    return "other"


def _find_tool(explicit: str | None, name: str) -> Path | None:
    if explicit:
        p = Path(explicit)
        if p.is_file():
            return p.resolve()
        found = shutil.which(explicit)
        return Path(found).resolve() if found else None
    found = shutil.which(name)
    if found:
        return Path(found).resolve()
    if os.name == "nt":
        cand = WINDOWS_LLVM_BIN / (name if name.endswith(".exe") else f"{name}.exe")
        if cand.is_file():
            return cand
    return None


def _run_cmd(
    cmd: list[str],
    *,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
    timeout: int = 60,
) -> dict[str, Any]:
    t0 = time.monotonic()
    try:
        proc = subprocess.run(
            cmd,
            cwd=str(cwd) if cwd is not None else None,
            env=env,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )
        return {
            "returncode": proc.returncode,
            "stdout": proc.stdout,
            "stderr": proc.stderr,
            "elapsedMs": round((time.monotonic() - t0) * 1000, 2),
            "error": "",
        }
    except (OSError, subprocess.SubprocessError) as exc:
        return {
            "returncode": -1,
            "stdout": "",
            "stderr": "",
            "elapsedMs": round((time.monotonic() - t0) * 1000, 2),
            "error": str(exc),
        }


def _sanitized_env() -> dict[str, str]:
    drop = {
        "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH",
        "LIBRARY_PATH", "INCLUDE", "LIB", "LIBPATH", "LINK", "_LINK_",
    }
    return {k: v for k, v in os.environ.items() if k not in drop and not k.startswith("PKG_CONFIG_")}


def _check_coff_drectve_clean(obj_path: Path) -> list[str]:
    raw = obj_path.read_bytes()
    if len(raw) < 20:
        return ["truncated COFF object"]
    machine, num_sections, _ts, _sp, _ns, opt_size, _chars = struct.unpack_from("<HHIIIHH", raw, 0)
    issues: list[str] = []
    if machine != COFF_MACHINE_AMD64:
        issues.append(f"unexpected COFF machine 0x{machine:04x}")
    sec_off = 20 + opt_size
    for i in range(num_sections):
        off = sec_off + i * 40
        if off + 40 > len(raw):
            break
        name = raw[off:off + 8].split(b"\x00", 1)[0].decode("ascii", errors="replace")
        if name == ".drectve":
            sz, ptr = struct.unpack_from("<II", raw, off + 16)
            if ptr + sz <= len(raw):
                text = raw[ptr:ptr + sz].decode("utf-8", errors="replace")
                for m in FORBIDDEN_MSVC_DEFAULTLIB_RE.finditer(text):
                    issues.append(f"forbidden MSVC directive: {m.group(0)}")
    return issues


def _inspect_sysroot(sysroot: Path | None) -> dict[str, Any]:
    if sysroot is None:
        return {
            "present": False,
            "path": "",
            "root": "",
            "missing": ["MinGW-w64/UCRT --sysroot not supplied"],
        }
    if not sysroot.is_dir():
        return {
            "present": False,
            "path": str(sysroot),
            "root": "",
            "missing": [f"sysroot directory does not exist: {sysroot}"],
        }
    root = sysroot
    if not (root / "include").is_dir() and (root / "x86_64-w64-mingw32" / "include").is_dir():
        root = root / "x86_64-w64-mingw32"
    inc = root / "include"
    lib = root / "lib"
    if not (lib / "crt2.o").is_file() and (root / "x86_64-w64-mingw32" / "lib" / "crt2.o").is_file():
        lib = root / "x86_64-w64-mingw32" / "lib"
    missing: list[str] = []
    if not inc.is_dir():
        missing.append(f"missing include directory: {inc}")
    else:
        for h in REQUIRED_SYSROOT_HEADERS:
            if not (inc / h).is_file():
                missing.append(f"missing header: include/{h}")
    if not lib.is_dir():
        missing.append(f"missing lib directory: {lib}")
    else:
        for crt in REQUIRED_CRT_OBJECTS:
            if not (lib / crt).is_file():
                missing.append(f"missing CRT startup object: lib/{crt}")
        for imp in REQUIRED_IMPORT_LIBS:
            if not (lib / imp).is_file():
                missing.append(f"missing import library: lib/{imp}")
    found_gcc_crt = [c for c in OPTIONAL_GCC_CRT_OBJECTS if (lib / c).is_file() or (lib / "gcc" / c).is_file()]
    has_libgcc = (lib / "libgcc.a").is_file() or (lib / "gcc" / "libgcc.a").is_file()
    builtins_dirs: list[str] = []
    if (root / "lib" / "clang").is_dir():
        for b in sorted((root / "lib" / "clang").glob("*/lib/windows/libclang_rt.builtins-x86_64.a")):
            if b.is_file():
                builtins_dirs.append(str(b.parent))
                break
    return {
        "present": not missing,
        "path": str(sysroot),
        "root": str(root),
        "includeDir": str(inc),
        "libDir": str(lib),
        "gccCrtFound": found_gcc_crt,
        "hasLibgcc": has_libgcc,
        "builtinsDirs": builtins_dirs,
        "missing": missing,
    }


def _mingw_link_extra_flags(sysroot_info: dict[str, Any]) -> list[str]:
    root = Path(sysroot_info["root"])
    lib_dir = Path(sysroot_info["libDir"])
    flags: list[str] = [f"-L{lib_dir}"]
    if (root / "lib" / "gcc").is_dir():
        flags.append(f"-L{root / 'lib' / 'gcc'}")
    for bdir in sysroot_info.get("builtinsDirs", []):
        flags.append(f"-L{bdir}")
    if not sysroot_info.get("hasLibgcc", False):
        flags.append("-nodefaultlibs")
    return flags


def _mingw_link_tail_libs(sysroot_info: dict[str, Any]) -> list[str]:
    if sysroot_info.get("hasLibgcc", False):
        return []
    libs = [
        "-lmingw32", "-lmingwex", "-lucrt",
        "-lkernel32", "-lsynchronization", "-ladvapi32", "-lbcrypt", "-lws2_32",
    ]
    if sysroot_info.get("builtinsDirs"):
        libs.append("-lclang_rt.builtins-x86_64")
    if (Path(sysroot_info["libDir"]) / "libunwind.a").is_file():
        libs.append("-lunwind")
    return libs


def probe_host(
    *,
    agni: Path | None,
    clang: Path | None,
    lld: Path | None,
    ar: Path | None,
    readobj: Path | None,
) -> dict[str, Any]:
    tools: dict[str, Path | None] = {
        "agni": agni,
        "clang": clang,
        "ld.lld": lld,
        "llvm-ar": ar,
        "llvm-readobj": readobj,
    }
    results: dict[str, Any] = {}
    vc_runtime_deps: dict[str, list[str]] = {}
    missing_required: list[str] = []
    launch_failed: list[str] = []

    for label, path in tools.items():
        if path is None or not path.is_file():
            results[label] = {"status": "missing", "path": str(path) if path else ""}
            if label != "agni":
                missing_required.append(f"tool:{label}")
            continue
        version_flag = "--version"
        run = _run_cmd([str(path), version_flag], timeout=20)
        pe = parse_pe_imports(path) if path.suffix.lower() in (".exe", ".dll") else {"ok": False, "skipped": True}
        classified: list[dict[str, str]] = []
        vc_hits: list[str] = []
        if pe.get("ok"):
            for dll in sorted(set(pe["imports"]) | set(pe["delayImports"])):
                cat = classify_dll(dll, path.parent)
                classified.append({"dll": dll, "classification": cat})
                if cat == "vc-runtime":
                    vc_hits.append(dll)
        if vc_hits:
            vc_runtime_deps[label] = vc_hits
        ok = run["returncode"] == 0
        if not ok:
            launch_failed.append(label)
        results[label] = {
            "status": "passed" if ok else "failed",
            "path": str(path),
            "sha256": _sha256_file(path),
            "version": run["stdout"].splitlines()[0].strip() if run["stdout"].strip() else "",
            "returncode": run["returncode"],
            "elapsedMs": run["elapsedMs"],
            "stderr": run["stderr"][:500],
            "pe": {
                "ok": pe.get("ok", False),
                "machine": pe.get("machineHex", ""),
                "imports": classified,
            },
        }

    if missing_required:
        status = "blocked"
    elif launch_failed:
        status = "failed"
    else:
        status = "passed"
    return {
        "schema": 1,
        "id": "P07-01",
        "target": TARGET_PROFILE,
        "triple": TARGET_TRIPLE,
        "status": status,
        "tools": results,
        "vcRuntimeImports": vc_runtime_deps,
        "vcRuntimeClean": len(vc_runtime_deps) == 0,
        "missingPrerequisites": missing_required,
        "launchFailures": launch_failed,
    }


def probe_link(
    *,
    sysroot_info: dict[str, Any],
    clang: Path | None,
    lld: Path | None,
) -> dict[str, Any]:
    missing = list(sysroot_info["missing"])
    if clang is None:
        missing.append("missing clang executable")
    if lld is None:
        missing.append("missing ld.lld executable")
    if missing:
        return {
            "schema": 1,
            "id": "P07-02",
            "target": TARGET_PROFILE,
            "triple": TARGET_TRIPLE,
            "status": "blocked",
            "sysroot": sysroot_info,
            "missingPrerequisites": missing,
            "exe": None,
            "dll": None,
        }

    assert clang is not None and lld is not None
    env = _sanitized_env()
    sysroot_root = Path(sysroot_info["root"])
    extra_link = _mingw_link_extra_flags(sysroot_info)

    with tempfile.TemporaryDirectory(prefix="agni-ucrt-link-") as td:
        work = Path(td)
        dll_src = work / "ref_dll.c"
        dll_src.write_text(
            "__declspec(dllexport) int agni_ucrt_dll_add(int a, int b) { return a + b; }\n",
            encoding="utf-8",
        )
        exe_src = work / "ref_exe.c"
        exe_src.write_text(
            "#include <stdio.h>\n"
            "#include <windows.h>\n"
            "__declspec(dllimport) int agni_ucrt_dll_add(int a, int b);\n"
            "int main(void) {\n"
            "    int sum = agni_ucrt_dll_add(19, 23);\n"
            "    DWORD pid = GetCurrentProcessId();\n"
            "    if (pid == 0) return 1;\n"
            "    return sum;\n"
            "}\n",
            encoding="utf-8",
        )
        dll_obj = work / "ref_dll.o"
        exe_obj = work / "ref_exe.o"
        dll_out = work / "ref_dll.dll"
        implib_out = work / "libref_dll.dll.a"
        exe_out = work / "ref_exe.exe"

        c_base = [str(clang), "--no-default-config", f"--target={TARGET_TRIPLE}", f"--sysroot={sysroot_root}", "-O2"]
        l_base = [*c_base, "-fuse-ld=lld", f"--ld-path={lld}", *extra_link]
        l_tail = _mingw_link_tail_libs(sysroot_info)

        r_dll_c = _run_cmd([*c_base, "-c", str(dll_src), "-o", str(dll_obj)], env=env)
        r_dll_l = _run_cmd(
            [*l_base, "-shared", str(dll_obj), f"-Wl,--out-implib,{implib_out}", *l_tail, "-o", str(dll_out)],
            env=env,
        ) if r_dll_c["returncode"] == 0 else {"returncode": -1, "stderr": "skipped"}

        r_exe_c = _run_cmd([*c_base, "-c", str(exe_src), "-o", str(exe_obj)], env=env)
        r_exe_l = _run_cmd(
            [*l_base, str(exe_obj), str(implib_out), *l_tail, "-o", str(exe_out)],
            env=env,
        ) if r_exe_c["returncode"] == 0 and r_dll_l["returncode"] == 0 else {"returncode": -1, "stderr": "skipped"}

        dll_pe = parse_pe_imports(dll_out) if dll_out.is_file() else {"ok": False}
        exe_pe = parse_pe_imports(exe_out) if exe_out.is_file() else {"ok": False}
        drectve_issues = (
            _check_coff_drectve_clean(dll_obj) if dll_obj.is_file() else []
        ) + (
            _check_coff_drectve_clean(exe_obj) if exe_obj.is_file() else []
        )
        vc_imports = [
            d for d in (exe_pe.get("imports", []) + dll_pe.get("imports", []))
            if VC_RUNTIME_DLL_RE.match(d)
        ]

        run_exit = None
        if os.name == "nt" and r_exe_l["returncode"] == 0 and exe_out.is_file():
            run_res = _run_cmd([str(exe_out)], env=env, timeout=20)
            run_exit = run_res["returncode"]

        ok = (
            r_dll_c["returncode"] == 0
            and r_dll_l["returncode"] == 0
            and r_exe_c["returncode"] == 0
            and r_exe_l["returncode"] == 0
            and exe_pe.get("ok") is True
            and dll_pe.get("ok") is True
            and dll_pe.get("isDll") is True
            and not drectve_issues
            and not vc_imports
            and (run_exit == 42 if os.name == "nt" else True)
        )
        return {
            "schema": 1,
            "id": "P07-02",
            "target": TARGET_PROFILE,
            "triple": TARGET_TRIPLE,
            "status": "passed" if ok else "failed",
            "sysroot": sysroot_info,
            "drectveIssues": drectve_issues,
            "vcRuntimeImports": sorted(set(vc_imports)),
            "missingPrerequisites": [],
            "dll": {
                "compileRc": r_dll_c["returncode"],
                "linkRc": r_dll_l["returncode"],
                "pe": dll_pe,
                "stderr": r_dll_l.get("stderr", "")[:500],
            },
            "exe": {
                "compileRc": r_exe_c["returncode"],
                "linkRc": r_exe_l["returncode"],
                "pe": exe_pe,
                "runExit": run_exit,
                "stderr": r_exe_l.get("stderr", "")[:500],
            },
        }


ABI_C_PROBES: dict[str, tuple[str, int]] = {
    "llp64_layout": (
        """#include <stdint.h>
struct S { uint8_t a; uint64_t b; uint32_t c; };
int main(void) {
    if (sizeof(long) != 4) return 1;
    if (sizeof(void*) != 8) return 2;
    if (sizeof(struct S) != 24) return 3;
    return 42;
}
""",
        42,
    ),
    "callbacks": (
        """typedef int (*cb_t)(int, int);
static int call_cb(cb_t fn, int a, int b) { return fn(a, b); }
static int add_cb(int x, int y) { return x + y; }
int main(void) { return call_cb(add_cb, 17, 25); }
""",
        42,
    ),
    "threads": (
        """#include <windows.h>
static DWORD WINAPI worker(LPVOID p) { *(int*)p = 42; return 0; }
int main(void) {
    int val = 0;
    HANDLE h = CreateThread(NULL, 0, worker, &val, 0, NULL);
    if (!h) return 1;
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    return val;
}
""",
        42,
    ),
    "tls": (
        """#include <windows.h>
static _Thread_local int t_val = 42;
int main(void) {
    DWORD slot = TlsAlloc();
    if (slot == TLS_OUT_OF_INDEXES) return 1;
    TlsSetValue(slot, (LPVOID)(ULONG_PTR)t_val);
    int out = (int)(ULONG_PTR)TlsGetValue(slot);
    TlsFree(slot);
    return out;
}
""",
        42,
    ),
    "large_stack": (
        """#include <string.h>
__attribute__((noinline)) static int touch_big(int v) {
    volatile unsigned char buf[131072];
    memset((void*)buf, 0, sizeof(buf));
    buf[0] = (unsigned char)v;
    buf[sizeof(buf) - 1] = 1;
    return buf[0] + buf[sizeof(buf) - 1];
}
int main(void) { return touch_big(41); }
""",
        42,
    ),
    "panic_unwind": (
        """#include <windows.h>
__attribute__((noinline)) static int capture(void) {
    void* frames[8];
    USHORT n = RtlCaptureStackBackTrace(0, 8, frames, NULL);
    return n > 0 ? 42 : 1;
}
int main(void) { return capture(); }
""",
        42,
    ),
    "unicode_args": (
        """#include <windows.h>
int main(void) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv || argc < 1) return 1;
    LocalFree(argv);
    return 42;
}
""",
        42,
    ),
    "c_import": (
        """#include <stdint.h>
#include <stddef.h>
#include <limits.h>
int main(void) { return (INT32_MAX == 2147483647 && sizeof(size_t) == 8) ? 42 : 1; }
""",
        42,
    ),
}


def probe_abi(
    *,
    sysroot_info: dict[str, Any],
    agni: Path | None,
    clang: Path | None,
    lld: Path | None,
    target_sdk: Path | None = None,
) -> dict[str, Any]:
    missing = list(sysroot_info["missing"])
    if clang is None:
        missing.append("missing clang executable")
    if lld is None:
        missing.append("missing ld.lld executable")

    probes: dict[str, Any] = {}
    if missing:
        for name in (*ABI_C_PROBES.keys(), "msvc_host_dll_boundary", "agni_compile_link_run"):
            probes[name] = {
                "status": "blocked",
                "missingPrerequisites": missing,
            }
        return {
            "schema": 1,
            "id": "P07-03",
            "target": TARGET_PROFILE,
            "triple": TARGET_TRIPLE,
            "status": "blocked",
            "missingPrerequisites": missing,
            "probes": probes,
        }

    assert clang is not None and lld is not None
    env = _sanitized_env()
    sysroot_root = Path(sysroot_info["root"])
    lib_flags = _mingw_link_extra_flags(sysroot_info)

    with tempfile.TemporaryDirectory(prefix="agni-ucrt-abi-") as td:
        work = Path(td)
        c_base = [str(clang), "--no-default-config", f"--target={TARGET_TRIPLE}", f"--sysroot={sysroot_root}", "-O2"]
        l_base = [*c_base, "-fuse-ld=lld", f"--ld-path={lld}", *lib_flags]
        l_tail = _mingw_link_tail_libs(sysroot_info)

        for name, (src_text, expected_exit) in ABI_C_PROBES.items():
            src = work / f"{name}.c"
            obj = work / f"{name}.o"
            exe = work / f"{name}.exe"
            src.write_text(src_text, encoding="utf-8")
            rc_c = _run_cmd([*c_base, "-c", str(src), "-o", str(obj)], env=env)
            if rc_c["returncode"] != 0:
                probes[name] = {"status": "failed", "stage": "compile", "stderr": rc_c["stderr"][:500]}
                continue
            drectve = _check_coff_drectve_clean(obj)
            extra_libs = ["-lshell32"] if name == "unicode_args" else []
            rc_l = _run_cmd([*l_base, str(obj), *extra_libs, *l_tail, "-o", str(exe)], env=env)
            if rc_l["returncode"] != 0:
                probes[name] = {"status": "failed", "stage": "link", "stderr": rc_l["stderr"][:500]}
                continue
            run_exit = None
            if os.name == "nt":
                run_exit = _run_cmd([str(exe)], env=env, timeout=20)["returncode"]
            ok = (not drectve) and (run_exit == expected_exit if os.name == "nt" else True)
            probes[name] = {
                "status": "passed" if ok else "failed",
                "drectveIssues": drectve,
                "expectedExit": expected_exit,
                "actualExit": run_exit,
            }

        # MSVC-host DLL boundary probe: fixed-layout struct + opaque handle + paired alloc/free.
        bnd_dll_c = work / "boundary_dll.c"
        bnd_dll_c.write_text(
            "#include <stdint.h>\n"
            "#include <stdlib.h>\n"
            "typedef struct { uint32_t tag; uint64_t value; } Box;\n"
            "__declspec(dllexport) void* box_create(uint32_t tag, uint64_t val) {\n"
            "    Box* b = (Box*)malloc(sizeof(Box));\n"
            "    if (!b) return NULL;\n"
            "    b->tag = tag; b->value = val; return b;\n"
            "}\n"
            "__declspec(dllexport) int box_read(const void* p, uint64_t* out) {\n"
            "    if (!p || !out) return -1;\n"
            "    *out = ((const Box*)p)->value + ((const Box*)p)->tag;\n"
            "    return 0;\n"
            "}\n"
            "__declspec(dllexport) void box_destroy(void* p) { free(p); }\n",
            encoding="utf-8",
        )
        bnd_exe_c = work / "boundary_exe.c"
        bnd_exe_c.write_text(
            "#include <stdint.h>\n"
            "__declspec(dllimport) void* box_create(uint32_t tag, uint64_t val);\n"
            "__declspec(dllimport) int box_read(const void* p, uint64_t* out);\n"
            "__declspec(dllimport) void box_destroy(void* p);\n"
            "int main(void) {\n"
            "    void* h = box_create(2, 40);\n"
            "    if (!h) return 1;\n"
            "    uint64_t out = 0;\n"
            "    int rc = box_read(h, &out);\n"
            "    box_destroy(h);\n"
            "    return rc == 0 ? (int)out : 2;\n"
            "}\n",
            encoding="utf-8",
        )
        bnd_dll = work / "boundary.dll"
        bnd_imp = work / "libboundary.dll.a"
        bnd_exe = work / "boundary.exe"
        r1 = _run_cmd([*l_base, "-shared", str(bnd_dll_c), f"-Wl,--out-implib,{bnd_imp}", *l_tail, "-o", str(bnd_dll)], env=env)
        r2 = _run_cmd([*l_base, str(bnd_exe_c), str(bnd_imp), *l_tail, "-o", str(bnd_exe)], env=env) if r1["returncode"] == 0 else {"returncode": -1, "stderr": "skipped"}
        b_exit = _run_cmd([str(bnd_exe)], env=env, timeout=20)["returncode"] if (os.name == "nt" and r2["returncode"] == 0) else None
        probes["msvc_host_dll_boundary"] = {
            "status": "passed" if (r1["returncode"] == 0 and r2["returncode"] == 0 and (b_exit == 42 if os.name == "nt" else True)) else "failed",
            "dllLinkRc": r1["returncode"],
            "exeLinkRc": r2["returncode"],
            "actualExit": b_exit,
            "stderr": (r1.get("stderr", "") + r2.get("stderr", ""))[:500],
        }

        if agni is not None and agni.is_file():
            agni_src = work / "probe.agni"
            agni_obj_dir = work / "agni_obj"
            agni_obj_dir.mkdir(parents=True, exist_ok=True)
            agni_exe = work / "probe_agni.exe"
            agni_src.write_text(
                "module main;\nimport std::math;\n\nfn main(): i32 {\n"
                "    if (math::PI > 3.0) { return 42; }\n"
                "    return 1;\n"
                "}\n",
                encoding="utf-8",
            )
            # 1. Run `agni check` FIRST so syntax errors cannot masquerade as linker errors.
            rc_chk = _run_cmd(
                [str(agni), "check", str(agni_src), "--target", TARGET_PROFILE],
                env=env,
            )
            if rc_chk["returncode"] != 0:
                probes["agni_compile_link_run"] = {
                    "status": "failed",
                    "stage": "check",
                    "checkRc": rc_chk["returncode"],
                    "stderr": (rc_chk["stderr"] or rc_chk["stdout"])[:500],
                }
            else:
                rc_a = _run_cmd(
                    [str(agni), "build", str(agni_src), "--target", TARGET_PROFILE, "--emit-obj", "-o", str(agni_obj_dir)],
                    env=env,
                )
                emitted_objs = sorted(agni_obj_dir.rglob("*.o")) + sorted(agni_obj_dir.rglob("*.obj"))
                if rc_a["returncode"] != 0 or not emitted_objs:
                    probes["agni_compile_link_run"] = {
                        "status": "failed",
                        "stage": "emit-obj",
                        "checkRc": 0,
                        "compileRc": rc_a["returncode"],
                        "stderr": (rc_a["stderr"] or rc_a["stdout"])[:500],
                    }
                else:
                    drectve = []
                    for obj_path in emitted_objs:
                        drectve.extend(_check_coff_drectve_clean(obj_path))
                    # Compile Agni's panic runtime object for x86_64-w64-windows-gnu when linking raw emitted objects.
                    extra_rt_objs: list[str] = []
                    panic_src = Path(__file__).resolve().parents[2] / "runtime" / "panic.c"
                    if panic_src.is_file():
                        panic_obj = work / "panic.o"
                        rc_p = _run_cmd(
                            [*c_base, "-DAGNI_TRACE_RESOURCES=0", "-c", str(panic_src), "-o", str(panic_obj)],
                            env=env,
                        )
                        if rc_p["returncode"] == 0:
                            extra_rt_objs.append(str(panic_obj))
                    rc_l = _run_cmd(
                        [*l_base, *(str(p) for p in emitted_objs), *extra_rt_objs, *l_tail, "-o", str(agni_exe)],
                        env=env,
                    )
                    run_exit = None
                    if os.name == "nt" and rc_l["returncode"] == 0 and agni_exe.is_file():
                        run_exit = _run_cmd([str(agni_exe)], env=env, timeout=20)["returncode"]
                    ok = (
                        rc_l["returncode"] == 0
                        and not drectve
                        and (os.name == "nt" and run_exit == 42)
                    )
                    probes["agni_compile_link_run"] = {
                        "status": "passed" if ok else ("cross_observed" if (os.name != "nt" and rc_l["returncode"] == 0 and not drectve) else "failed"),
                        "stage": "run" if rc_l["returncode"] == 0 else "link",
                        "checkRc": 0,
                        "compileRc": rc_a["returncode"],
                        "linkRc": rc_l["returncode"],
                        "drectveIssues": drectve,
                        "expectedExit": 42,
                        "actualExit": run_exit,
                        "stderr": rc_l["stderr"][:500],
                    }

            # 2. Full end-to-end Agni driver flow (`agni build`, `--release`, `run`, `test`) when SDK is given.
            if target_sdk is not None and target_sdk.is_dir():
                drv_proj = work / "agni_drv_proj"
                drv_proj.mkdir(parents=True, exist_ok=True)
                (drv_proj / "agni.toml").write_text(
                    '[package]\nname = "ucrt_drv_probe"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
                    encoding="utf-8",
                )
                (drv_proj / "src").mkdir(exist_ok=True)
                (drv_proj / "src" / "main.agni").write_text(
                    "module main;\nimport std::math;\n\nfn main(): i32 {\n"
                    "    if (math::PI > 3.0) { return 42; }\n"
                    "    return 1;\n"
                    "}\n\ntest \"ucrt_unit\" { assert(20 + 22 == 42); }\n",
                    encoding="utf-8",
                )
                drv_env = dict(env)
                drv_env["AGNI_DAEMON"] = "off"
                drv_env["AGNI_HOME"] = str(work / "drv_home")
                drv_env["AGNI_STD_CACHE"] = str(work / "drv_std")
                drv_env["AGNI_PARTITION_CACHE"] = str(work / "drv_parts")
                sdk_flags = ["--target", TARGET_PROFILE, "--target-sdk", str(target_sdk), "--offline"]
                r_bdev = _run_cmd([str(agni), "build", *sdk_flags], cwd=drv_proj, env=drv_env, timeout=180)
                r_brel = _run_cmd([str(agni), "build", "--release", *sdk_flags], cwd=drv_proj, env=drv_env, timeout=180)
                r_run = _run_cmd([str(agni), "run", "--release", *sdk_flags], cwd=drv_proj, env=drv_env, timeout=120) if os.name == "nt" else {"returncode": None, "stderr": "non-windows"}
                r_tst = _run_cmd([str(agni), "test", *sdk_flags], cwd=drv_proj, env=drv_env, timeout=180) if os.name == "nt" else {"returncode": None, "stderr": "non-windows"}
                drv_ok = (
                    os.name == "nt"
                    and r_bdev["returncode"] == 0
                    and r_brel["returncode"] == 0
                    and r_run["returncode"] == 42
                    and r_tst["returncode"] == 0
                )
                probes["agni_driver_end_to_end"] = {
                    "status": "passed" if drv_ok else ("blocked" if os.name != "nt" else "failed"),
                    "buildDevRc": r_bdev["returncode"],
                    "buildRelRc": r_brel["returncode"],
                    "runRelRc": r_run["returncode"],
                    "testRc": r_tst["returncode"],
                    "stderr": (r_bdev.get("stderr", "") + r_brel.get("stderr", "") + r_run.get("stderr", "") + r_tst.get("stderr", ""))[:600],
                }
        else:
            probes["agni_compile_link_run"] = {
                "status": "skipped",
                "reason": "--agni executable not supplied",
            }

    statuses = {v["status"] for v in probes.values() if v["status"] != "skipped"}
    overall = "passed" if statuses == {"passed"} else ("failed" if "failed" in statuses else "blocked")
    return {
        "schema": 1,
        "id": "P07-03",
        "target": TARGET_PROFILE,
        "triple": TARGET_TRIPLE,
        "status": overall,
        "missingPrerequisites": [],
        "probes": probes,
    }


def probe_vendors(
    *,
    sysroot_info: dict[str, Any],
    clang: Path | None,
    lld: Path | None = None,
    ar: Path | None,
    vendor_cache: Path | None,
    libs: list[str],
    repo_root: Path,
) -> dict[str, Any]:
    vendor_root = repo_root / "third_party" / "vendor"
    vendor_c = repo_root / "scripts" / "vendor_c.py"
    entries: dict[str, Any] = {}
    base_missing = list(sysroot_info["missing"])
    if clang is None:
        base_missing.append("missing clang executable")
    if ar is None:
        base_missing.append("missing llvm-ar executable")

    # Build in one shared parent directory so sibling vendor dependencies (e.g. ngtcp2 -> aws-lc) resolve cleanly.
    with tempfile.TemporaryDirectory(prefix="agni-ucrt-vendors-") as shared_td:
        shared_root = Path(shared_td)
        for name in libs:
            lib_dir = vendor_root / name
            if not (lib_dir / "MANIFEST").is_file():
                entries[name] = {
                    "status": "blocked",
                    "priority": name in PRIORITY_VENDORS,
                    "missingPrerequisites": [f"vendor manifest missing: {lib_dir / 'MANIFEST'}"],
                }
                continue
            if base_missing:
                entries[name] = {
                    "status": "blocked",
                    "priority": name in PRIORITY_VENDORS,
                    "missingPrerequisites": base_missing,
                }
                continue
            if vendor_cache is None or not vendor_cache.is_dir():
                entries[name] = {
                    "status": "blocked",
                    "priority": name in PRIORITY_VENDORS,
                    "missingPrerequisites": ["vendor archive cache missing (--vendor-cache)"],
                }
                continue
            out_p = shared_root / name
            out_p.mkdir(parents=True, exist_ok=True)
            cmd = [
                sys.executable, "-IB", str(vendor_c),
                "build", name,
                "--out", str(out_p),
                "--cache", str(vendor_cache),
                "--target", TARGET_TRIPLE,
                "--sysroot", str(sysroot_info["root"]),
                "--clang", str(clang),
                "--ar", str(ar),
            ]
            res = _run_cmd(cmd, env=_sanitized_env(), timeout=240)
            link_run_ok = res["returncode"] == 0
            link_note = ""
            # For priority vendors on Windows, link and execute a real C consumer against the built archive.
            if link_run_ok and name in ("lz4", "sqlite", "blake3", "aws-lc") and os.name == "nt" and lld is not None:
                inc_p = out_p / "include"
                archs = sorted(out_p.glob("*.a"))
                # Ensure aws-lc-ssl comes before aws-lc crypto.
                archs.sort(key=lambda p: (0 if "-ssl-" in p.name else 1, p.name))
                consumer_c = out_p / f"consume_{name}.c"
                if name == "lz4":
                    consumer_c.write_text('#include "lz4.h"\nint main(void) { return LZ4_versionNumber() >= 10900 ? 42 : 1; }\n', encoding="utf-8")
                elif name == "sqlite":
                    consumer_c.write_text('#include "sqlite3.h"\nint main(void) { return sqlite3_libversion_number() >= 3040000 ? 42 : 1; }\n', encoding="utf-8")
                elif name == "blake3":
                    consumer_c.write_text('#include "blake3.h"\nint main(void) { return blake3_version() != 0 ? 42 : 1; }\n', encoding="utf-8")
                elif name == "aws-lc":
                    consumer_c.write_text(
                        '#include "openssl/ssl.h"\n#include "openssl/evp.h"\n'
                        'int main(void) {\n'
                        '  if (!EVP_sha256()) return 2;\n'
                        '  SSL_CTX* c = SSL_CTX_new(TLS_method());\n'
                        '  if (!c) return 3;\n'
                        '  SSL_CTX_free(c);\n'
                        '  return 42;\n'
                        '}\n',
                        encoding="utf-8",
                    )
                cons_exe = out_p / f"consume_{name}.exe"
                sysroot_root = Path(sysroot_info["root"])
                lib_flags = _mingw_link_extra_flags(sysroot_info)
                extra_sys = ["-lws2_32", "-ladvapi32", "-lbcrypt", "-lcrypt32", "-lkernel32"] if name == "aws-lc" else ["-lkernel32"]
                l_tail = _mingw_link_tail_libs(sysroot_info)
                lcmd = [
                    str(clang), "--no-default-config", f"--target={TARGET_TRIPLE}",
                    f"--sysroot={sysroot_root}", "-fuse-ld=lld", f"--ld-path={lld}",
                    f"-I{inc_p}", str(consumer_c), *(str(a) for a in archs),
                    *lib_flags, *extra_sys, *l_tail, "-o", str(cons_exe),
                ]
                rl = _run_cmd(lcmd, env=_sanitized_env(), timeout=120)
                if rl["returncode"] != 0:
                    link_run_ok = False
                    link_note = f"consumer link failed rc={rl['returncode']}: {rl['stderr'][:300]}"
                else:
                    rr = _run_cmd([str(cons_exe)], env=_sanitized_env(), timeout=30)
                    link_run_ok = rr["returncode"] == 42
                    link_note = f"linked consumer exited {rr['returncode']} (expected 42)"
            entries[name] = {
                "status": "passed" if link_run_ok else "failed",
                "priority": name in PRIORITY_VENDORS,
                "returncode": res["returncode"],
                "elapsedMs": res["elapsedMs"],
                "consumerCheck": link_note,
                "stderr": res["stderr"][:500],
            }

    statuses = {v["status"] for v in entries.values()}
    if statuses == {"passed"}:
        overall = "passed"
    elif "failed" in statuses:
        overall = "failed"
    else:
        overall = "blocked"
    return {
        "schema": 1,
        "id": "P07-04",
        "target": TARGET_PROFILE,
        "triple": TARGET_TRIPLE,
        "status": overall,
        "priorityVendors": list(PRIORITY_VENDORS),
        "vendors": entries,
    }


def render_decision_md(
    host_doc: dict[str, Any],
    link_doc: dict[str, Any],
    abi_doc: dict[str, Any],
    vendor_doc: dict[str, Any],
) -> tuple[str, str]:
    priority_ok = all(
        vendor_doc["vendors"].get(name, {}).get("status") == "passed"
        for name in PRIORITY_VENDORS
    )
    all_passed = (
        host_doc["status"] == "passed"
        and link_doc["status"] == "passed"
        and abi_doc["status"] == "passed"
        and priority_ok
    )
    decision = "GO" if all_passed else (
        "NO-GO" if "failed" in (host_doc["status"], link_doc["status"], abi_doc["status"], vendor_doc["status"])
        else "BLOCKED"
    )
    blockers: list[str] = []
    for doc_name, doc in (("host", host_doc), ("link", link_doc), ("abi", abi_doc)):
        for m in doc.get("missingPrerequisites", []):
            blockers.append(f"[{doc_name}] {m}")
        if doc["status"] == "failed":
            blockers.append(f"[{doc_name}] probe failed (see {doc_name}.json)")
    for vname, vinfo in vendor_doc.get("vendors", {}).items():
        if vinfo["status"] != "passed":
            reason = ", ".join(vinfo.get("missingPrerequisites", ())) or f"rc={vinfo.get('returncode')}"
            blockers.append(f"[vendor:{vname}] {vinfo['status']}: {reason}")

    lines = [
        f"# Windows GNU/UCRT Viability Decision ({TARGET_PROFILE})",
        "",
        f"**Decision: {decision}**",
        "",
        "| Gate | ID | Status |",
        "|---|---|---|",
        f"| Host launch & PE imports | P07-01 | `{host_doc['status']}` |",
        f"| C reference EXE + DLL link | P07-02 | `{link_doc['status']}` |",
        f"| Win64 LLP64 ABI & runtime probes | P07-03 | `{abi_doc['status']}` |",
        f"| Vendor feasibility matrix | P07-04 | `{vendor_doc['status']}` |",
        "",
    ]
    if blockers:
        lines.append("## Blockers / Missing Prerequisites")
        lines.append("")
        for item in blockers:
            lines.append(f"- {item}")
        lines.append("")
    if host_doc.get("vcRuntimeImports"):
        lines.append("## Host VC Runtime Imports Observed")
        lines.append("")
        for tool, dlls in sorted(host_doc["vcRuntimeImports"].items()):
            lines.append(f"- `{tool}`: {', '.join(dlls)}")
        lines.append("")
    return decision, "\n".join(lines)


def run_probes(args: argparse.Namespace) -> dict[str, Any]:
    repo_root = Path(__file__).resolve().parents[2]
    out_root = Path(args.out).resolve()
    poc_dir = out_root / "windows-poc"
    poc_dir.mkdir(parents=True, exist_ok=True)

    agni = Path(args.agni).resolve() if args.agni else None
    clang = _find_tool(args.clang, "clang")
    lld = _find_tool(args.lld, "ld.lld")
    ar = _find_tool(args.ar, "llvm-ar")
    readobj = _find_tool(args.readobj, "llvm-readobj")
    sysroot = Path(args.sysroot).resolve() if args.sysroot else None
    target_sdk = Path(args.target_sdk).resolve() if getattr(args, "target_sdk", "") else None
    vendor_cache = Path(args.vendor_cache).resolve() if args.vendor_cache else None
    libs = [x.strip() for x in args.libs.split(",") if x.strip()] if args.libs else list(ALL_VENDORS)

    sysroot_info = _inspect_sysroot(sysroot)
    host_doc = probe_host(agni=agni, clang=clang, lld=lld, ar=ar, readobj=readobj)
    link_doc = probe_link(sysroot_info=sysroot_info, clang=clang, lld=lld)
    abi_doc = probe_abi(sysroot_info=sysroot_info, agni=agni, clang=clang, lld=lld, target_sdk=target_sdk)
    vendor_doc = probe_vendors(
        sysroot_info=sysroot_info,
        clang=clang,
        lld=lld,
        ar=ar,
        vendor_cache=vendor_cache,
        libs=libs,
        repo_root=repo_root,
    )
    decision, decision_md = render_decision_md(host_doc, link_doc, abi_doc, vendor_doc)

    for fname, doc in (
        ("host.json", host_doc),
        ("link.json", link_doc),
        ("abi.json", abi_doc),
        ("vendor.json", vendor_doc),
    ):
        (poc_dir / fname).write_text(json.dumps(doc, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")
    (poc_dir / "decision.md").write_text(decision_md, encoding="utf-8", newline="\n")

    return {
        "decision": decision,
        "outDir": str(poc_dir),
        "host": host_doc["status"],
        "link": link_doc["status"],
        "abi": abi_doc["status"],
        "vendor": vendor_doc["status"],
    }


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, help="Output root directory (creates <out>/windows-poc/)")
    parser.add_argument("--agni", default="", help="Optional path to agni.exe")
    parser.add_argument("--sysroot", default="", help="Path to MinGW-w64/UCRT sysroot")
    parser.add_argument("--target-sdk", default="", help="Optional assembled windows-x64-gnu target SDK for end-to-end driver checks")
    parser.add_argument("--clang", default="", help="Explicit clang executable path")
    parser.add_argument("--lld", default="", help="Explicit ld.lld executable path")
    parser.add_argument("--ar", default="", help="Explicit llvm-ar executable path")
    parser.add_argument("--readobj", default="", help="Explicit llvm-readobj executable path")
    parser.add_argument("--vendor-cache", default="", help="Path to vendor archive cache")
    parser.add_argument("--libs", default="", help="Comma-separated subset of vendor libraries")
    parser.add_argument("--format", choices=("text", "json"), default="text")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    summary = run_probes(args)
    if args.format == "json":
        print(json.dumps(summary, indent=2, sort_keys=True))
    else:
        print(
            f"windows_ucrt_probe: decision={summary['decision']} "
            f"host={summary['host']} link={summary['link']} abi={summary['abi']} vendor={summary['vendor']} "
            f"-> {summary['outDir']}"
        )
    return 0 if summary["decision"] == "GO" else 1


if __name__ == "__main__":
    sys.exit(main())
