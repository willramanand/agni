"""Unit and integration tests for Phase 01 portable toolchain policy, inventory, and probes."""

from __future__ import annotations

import csv
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
SCRIPTS = ROOT / "scripts"
sys.path.insert(0, str(SCRIPTS))

import stage_vendors  # noqa: E402
from toolchain import (  # noqa: E402
    HOST_TOOLCHAINS_PATH,
    POLICY_PATH,
    load_host_toolchains,
    load_portable_policy,
    resolve_profile_llvm_pin,
)
from toolchain import baseline_probe, inventory  # noqa: E402
import vendor_c  # noqa: E402


def _build_synthetic_pe32_plus(
    imports: list[str],
    delay_imports: list[str] | None = None,
    *,
    machine: int = 0x8664,
    pe32: bool = False,
    delay_use_va: bool = False,
) -> bytes:
    """Construct a minimal valid PE32+ (or PE32) binary with import and delay-load directories."""
    delay_imports = delay_imports or []
    image_base = 0x00400000 if pe32 else 0x140000000
    rdata_va = 0x2000
    rdata_raw = 0x200

    # Build .rdata payload: import descriptors, delay descriptors, then null-terminated DLL names
    imp_desc_bytes = bytearray()
    delay_desc_bytes = bytearray()
    strings_bytes = bytearray()

    imp_table_size = (len(imports) + 1) * 20 if imports else 0
    delay_table_size = (len(delay_imports) + 1) * 32 if delay_imports else 0
    strings_start_rva = rdata_va + imp_table_size + delay_table_size

    def add_str(name: str) -> int:
        rva = strings_start_rva + len(strings_bytes)
        strings_bytes.extend(name.encode("ascii") + b"\x00")
        return rva

    for dll in imports:
        name_rva = add_str(dll)
        # OriginalFirstThunk, TimeDateStamp, ForwarderChain, Name, FirstThunk
        imp_desc_bytes.extend(struct.pack("<IIIII", 0, 0, 0, name_rva, 0))
    if imports:
        imp_desc_bytes.extend(b"\x00" * 20)

    for dll in delay_imports:
        name_rva = add_str(dll)
        attrs = 0 if delay_use_va else 1
        dll_val = (image_base + name_rva) if delay_use_va else name_rva
        # Attributes, DllNameRVA, ModuleHandle, IAT, INT, BoundIAT, UnloadInfo, TimeDateStamp
        delay_desc_bytes.extend(struct.pack("<IIIIIIII", attrs, dll_val, 0, 0, 0, 0, 0, 0))
    if delay_imports:
        delay_desc_bytes.extend(b"\x00" * 32)

    rdata_payload = bytes(imp_desc_bytes + delay_desc_bytes + strings_bytes)
    rdata_raw_size = ((len(rdata_payload) + 0x1FF) // 0x200) * 0x200
    rdata_padded = rdata_payload.ljust(max(rdata_raw_size, 0x200), b"\x00")

    pe_off = 0x80
    num_sections = 1
    dd_base = 96 if pe32 else 112
    opt_size = dd_base + 16 * 8

    dos = bytearray(pe_off)
    dos[0:2] = b"MZ"
    struct.pack_into("<I", dos, 0x3C, pe_off)

    coff = struct.pack(
        "<4sHHIIIHH",
        b"PE\x00\x00",
        machine,
        num_sections,
        0,
        0,
        0,
        opt_size,
        0x0022,
    )

    opt = bytearray(opt_size)
    if pe32:
        struct.pack_into("<H", opt, 0, 0x10B)  # PE32 magic
        struct.pack_into("<I", opt, 28, image_base)
        struct.pack_into("<I", opt, 92, 16)
    else:
        struct.pack_into("<H", opt, 0, 0x20B)  # PE32+ magic
        struct.pack_into("<Q", opt, 24, image_base)
        struct.pack_into("<I", opt, 108, 16)
    struct.pack_into("<I", opt, 32, 0x1000)  # SectionAlignment
    struct.pack_into("<I", opt, 36, 0x200)  # FileAlignment
    struct.pack_into("<I", opt, 56, rdata_va + len(rdata_padded))  # SizeOfImage
    struct.pack_into("<I", opt, 60, 0x200)  # SizeOfHeaders

    if imports:
        struct.pack_into("<II", opt, dd_base + 1 * 8, rdata_va, imp_table_size)
    if delay_imports:
        struct.pack_into("<II", opt, dd_base + 13 * 8, rdata_va + imp_table_size, delay_table_size)

    sec = struct.pack(
        "<8sIIIIIIHHI",
        b".rdata\x00\x00",
        len(rdata_payload),
        rdata_va,
        len(rdata_padded),
        rdata_raw,
        0,
        0,
        0,
        0,
        0x40000040,
    )

    header = bytes(dos) + coff + bytes(opt) + sec
    header_padded = header.ljust(rdata_raw, b"\x00")
    return header_padded + rdata_padded


def _build_synthetic_elf64(
    *,
    machine: int = 62,
    interpreter: str | None = "/lib64/ld-linux-x86-64.so.2",
    soname: str | None = None,
    needed: list[str] | None = None,
    rpath: str | None = None,
    runpath: str | None = None,
    verneed: list[tuple[str, list[str]]] | None = None,
) -> bytes:
    """Construct a minimal valid ELF64 LSB binary with PT_LOAD, PT_INTERP, PT_DYNAMIC."""
    needed = needed or []
    verneed = verneed or []
    base_vaddr = 0x400000

    # Layout starts after ELF64 header (64) + 3 phdrs (3*56=168) = 232 (aligned to 0x100)
    ehdr_size = 64
    phnum = 2 + (1 if interpreter else 0)
    ph_off = ehdr_size
    data_off = 0x200

    # Build dynstr starting with NUL byte
    dynstr = bytearray(b"\x00")

    def add_dynstr(text: str) -> int:
        off = len(dynstr)
        dynstr.extend(text.encode("utf-8") + b"\x00")
        return off

    dyn_entries: list[tuple[int, int]] = []
    for lib in needed:
        dyn_entries.append((inventory.DT_NEEDED, add_dynstr(lib)))
    if soname:
        dyn_entries.append((inventory.DT_SONAME, add_dynstr(soname)))
    if rpath:
        dyn_entries.append((inventory.DT_RPATH, add_dynstr(rpath)))
    if runpath:
        dyn_entries.append((inventory.DT_RUNPATH, add_dynstr(runpath)))

    interp_bytes = (interpreter.encode("ascii") + b"\x00") if interpreter else b""
    interp_off = data_off
    dyn_off = interp_off + ((len(interp_bytes) + 15) & ~15)

    # Reserve verneed blob after dyn entries (we compute final offsets first)
    num_dyn = len(dyn_entries) + 3 + (2 if verneed else 0)  # STRTAB, STRSZ, NULL (+ VERNEED/NUM)
    dyn_size = num_dyn * 16
    dynstr_off = dyn_off + dyn_size

    # Build verneed referencing dynstr offsets
    verneed_blob = bytearray()
    for vn_idx, (vn_file, versions) in enumerate(verneed):
        file_str_off = add_dynstr(vn_file)
        vn_pos = len(verneed_blob)
        aux_offset = 16
        aux_blob = bytearray()
        for a_idx, vname in enumerate(versions):
            vname_off = add_dynstr(vname)
            vna_next = 16 if a_idx + 1 < len(versions) else 0
            aux_blob.extend(struct.pack("<IHHII", 0, 0, a_idx + 2, vname_off, vna_next))
        vn_next = (16 + len(aux_blob)) if vn_idx + 1 < len(verneed) else 0
        verneed_blob.extend(struct.pack("<HHIII", 1, len(versions), file_str_off, aux_offset, vn_next))
        verneed_blob.extend(aux_blob)

    verneed_off = dynstr_off + ((len(dynstr) + 7) & ~7)
    total_size = verneed_off + len(verneed_blob)
    if total_size < 0x400:
        total_size = 0x400

    dyn_entries.append((inventory.DT_STRTAB, base_vaddr + dynstr_off))
    dyn_entries.append((inventory.DT_STRSZ, len(dynstr)))
    if verneed:
        dyn_entries.append((inventory.DT_VERNEED, base_vaddr + verneed_off))
        dyn_entries.append((inventory.DT_VERNEEDNUM, len(verneed)))
    dyn_entries.append((inventory.DT_NULL, 0))

    out = bytearray(total_size)
    # ELF64 header
    out[0:16] = b"\x7fELF\x02\x01\x01" + b"\x00" * 9
    struct.pack_into(
        "<HHIQQQIHHHHHH",
        out,
        16,
        3,  # ET_DYN
        machine,
        1,  # EV_CURRENT
        base_vaddr + data_off,
        ph_off,
        0,  # e_shoff
        0,
        64,  # e_ehsize
        56,  # e_phentsize
        phnum,
        64,  # e_shentsize
        0,  # e_shnum
        0,
    )

    ph_cursor = ph_off
    # PT_LOAD covering entire file
    struct.pack_into(
        "<IIQQQQQQ", out, ph_cursor, inventory.PT_LOAD, 5, 0, base_vaddr, base_vaddr, total_size, total_size, 0x1000
    )
    ph_cursor += 56
    if interpreter:
        struct.pack_into(
            "<IIQQQQQQ",
            out,
            ph_cursor,
            inventory.PT_INTERP,
            4,
            interp_off,
            base_vaddr + interp_off,
            base_vaddr + interp_off,
            len(interp_bytes),
            len(interp_bytes),
            1,
        )
        ph_cursor += 56
        out[interp_off : interp_off + len(interp_bytes)] = interp_bytes
    struct.pack_into(
        "<IIQQQQQQ",
        out,
        ph_cursor,
        inventory.PT_DYNAMIC,
        6,
        dyn_off,
        base_vaddr + dyn_off,
        base_vaddr + dyn_off,
        len(dyn_entries) * 16,
        len(dyn_entries) * 16,
        8,
    )

    for idx, (tag, val) in enumerate(dyn_entries):
        struct.pack_into("<qQ", out, dyn_off + idx * 16, tag, val)
    out[dynstr_off : dynstr_off + len(dynstr)] = dynstr
    out[verneed_off : verneed_off + len(verneed_blob)] = verneed_blob
    return bytes(out)


class TestPortableToolchainsPolicy(unittest.TestCase):
    def setUp(self) -> None:
        self.policy = load_portable_policy(POLICY_PATH)
        self.host_toolchains = load_host_toolchains(HOST_TOOLCHAINS_PATH)

    def test_no_raw_llvm_versions_in_policy(self) -> None:
        raw = POLICY_PATH.read_text(encoding="utf-8")
        # Must reference HostToolchains.json pin keys, never copy raw LLVM version strings.
        for version in self.host_toolchains.get("versions", {}):
            self.assertNotIn(version, raw, f"raw LLVM version {version!r} leaked into PortableToolchains.json")
        self.assertIsNone(re.search(r"\b23\.\d+\.\d+\b", raw))
        self.assertEqual(self.policy["hostToolchainsFile"], "cmake/HostToolchains.json")

    def test_profiles_and_pin_resolution(self) -> None:
        profiles = self.policy["profiles"]
        self.assertEqual(
            set(profiles.keys()),
            {"linux-x64", "linux-arm64", "windows-x64", "windows-x64-gnu"},
        )
        for name in profiles:
            rel = resolve_profile_llvm_pin(self.policy, self.host_toolchains, name, pin_kind="release")
            loc = resolve_profile_llvm_pin(self.policy, self.host_toolchains, name, pin_kind="local")
            self.assertRegex(rel, r"^\d+\.\d+\.\d+$")
            self.assertRegex(loc, r"^\d+\.\d+\.\d+$")

        # Windows MSVC stays legacy default; windows-x64-gnu is separate experimental UCRT
        self.assertTrue(profiles["windows-x64"]["defaultForLegacy"])
        self.assertFalse(profiles["windows-x64"]["defaultForPortable"])
        self.assertFalse(profiles["windows-x64"]["experimental"])
        self.assertTrue(profiles["windows-x64-gnu"]["experimental"])
        self.assertFalse(profiles["windows-x64-gnu"]["defaultForLegacy"])
        self.assertEqual(profiles["windows-x64-gnu"]["libc"], "ucrt")
        self.assertEqual(profiles["windows-x64-gnu"]["linkFlavor"], "coff-gnu")

    def test_all_11_vendors_match_manifests(self) -> None:
        vendors = self.policy["vendors"]
        self.assertEqual(set(vendors.keys()), set(stage_vendors.LIBRARIES))
        self.assertEqual(len(vendors), 11)
        total_archives = 0
        for name in stage_vendors.LIBRARIES:
            manifest, archives, _ = vendor_c.stage_layout(vendor_c.VENDOR / name)
            recipe = vendor_c.read_recipe(vendor_c.VENDOR / name)
            entry = vendors[name]
            self.assertEqual(entry["version"], manifest["version"])
            self.assertEqual(entry["sha256"], manifest["sha256"])
            self.assertEqual(entry["url"], manifest["url"])
            self.assertEqual(entry["license"], manifest["license"])
            self.assertEqual(entry["licenseSha256"], manifest["license_sha256"])
            self.assertEqual(entry["archives"], archives)
            self.assertEqual(entry["deps"], recipe.get("deps", []))
            self.assertEqual(entry["prefixMode"], recipe.get("prefix_mode"))
            total_archives += len(archives)
        self.assertEqual(total_archives, 12)
        self.assertEqual(self.policy["vendorSummary"]["providerCount"], 11)
        self.assertEqual(self.policy["vendorSummary"]["archiveCount"], 12)

    def test_archive_limits_and_os_baselines(self) -> None:
        limits = self.policy["archiveLimits"]
        for key in ("default", "portable-host", "optional-sdk", "legacy-host", "manifest-json"):
            cfg = limits[key]
            self.assertGreater(cfg["maxCompressedBytes"], 0)
            self.assertGreaterEqual(cfg["maxExpandedBytes"], cfg["maxCompressedBytes"])
            self.assertGreater(cfg["maxEntryCount"], 0)
            self.assertGreater(cfg["maxFileBytes"], 0)
            self.assertGreater(cfg["maxPathDepth"], 0)
            self.assertTrue(cfg["forbidSymlinks"])
            self.assertTrue(cfg["forbidHardlinks"])
            self.assertTrue(cfg["forbidSpecialFiles"])
            self.assertTrue(cfg["forbidReparsePoints"])

        self.assertEqual(set(self.policy["osBaselines"].keys()), {"linux-x64", "linux-arm64", "windows"})
        self.assertIn("msvcp140.dll", self.policy["osBaselines"]["windows"]["forbiddenVcRuntimeImports"])
        self.assertIn("vcruntime140.dll", self.policy["osBaselines"]["windows"]["forbiddenVcRuntimeImports"])
        self.assertIn("vcruntime140_1.dll", self.policy["osBaselines"]["windows"]["forbiddenVcRuntimeImports"])


class TestBinaryParsersAndClassification(unittest.TestCase):
    def setUp(self) -> None:
        self.policy = load_portable_policy(POLICY_PATH)

    def test_pe32_plus_imports_and_delay_loads_rva(self) -> None:
        pe = _build_synthetic_pe32_plus(
            imports=[
                "KERNEL32.dll",
                "MSVCP140.dll",
                "VCRUNTIME140.dll",
                "VCRUNTIME140_1.dll",
                "api-ms-win-crt-runtime-l1-1-0.dll",
            ],
            delay_imports=["LLVM-C.dll", "dbghelp.dll"],
        )
        parsed = inventory.parse_pe_imports(pe)
        self.assertEqual(parsed["format"], "pe")
        self.assertEqual(parsed["peType"], "PE32+")
        self.assertEqual(parsed["machine"], "IMAGE_FILE_MACHINE_AMD64")
        self.assertEqual(parsed["errors"], [])
        self.assertEqual(
            parsed["imports"],
            [
                "KERNEL32.dll",
                "MSVCP140.dll",
                "VCRUNTIME140.dll",
                "VCRUNTIME140_1.dll",
                "api-ms-win-crt-runtime-l1-1-0.dll",
            ],
        )
        self.assertEqual(parsed["delayImports"], ["LLVM-C.dll", "dbghelp.dll"])

    def test_pe32_delay_load_legacy_va_mode(self) -> None:
        pe = _build_synthetic_pe32_plus(
            imports=["KERNEL32.dll"],
            delay_imports=["libclang.dll"],
            machine=0x014C,
            pe32=True,
            delay_use_va=True,
        )
        parsed = inventory.parse_pe_imports(pe)
        self.assertEqual(parsed["peType"], "PE32")
        self.assertEqual(parsed["errors"], [])
        self.assertEqual(parsed["delayImports"], ["libclang.dll"])

    def test_pe_invalid_rejected(self) -> None:
        with self.assertRaises(ValueError):
            inventory.parse_pe_imports(b"not a pe file")

    def test_elf64_dynamic_parsing_x64_and_arm64(self) -> None:
        elf = _build_synthetic_elf64(
            machine=62,
            interpreter="/lib64/ld-linux-x86-64.so.2",
            soname="libsample.so.1",
            needed=["libc.so.6", "libm.so.6", "libLLVM-23.so"],
            rpath="/home/builder/llvm/lib",
            runpath="$ORIGIN/../lib/agni/llvm/lib:/usr/local/lib",
            verneed=[("libc.so.6", ["GLIBC_2.2.5", "GLIBC_2.34"])],
        )
        parsed = inventory.parse_elf_dynamic(elf)
        self.assertEqual(parsed["format"], "elf64")
        self.assertEqual(parsed["machine"], "EM_X86_64")
        self.assertEqual(parsed["interpreter"], "/lib64/ld-linux-x86-64.so.2")
        self.assertEqual(parsed["soname"], "libsample.so.1")
        self.assertEqual(parsed["needed"], ["libc.so.6", "libm.so.6", "libLLVM-23.so"])
        self.assertEqual(parsed["rpath"], ["/home/builder/llvm/lib"])
        self.assertEqual(parsed["runpath"], ["$ORIGIN/../lib/agni/llvm/lib", "/usr/local/lib"])
        self.assertEqual(parsed["verneed"], [{"file": "libc.so.6", "versions": ["GLIBC_2.2.5", "GLIBC_2.34"]}])
        self.assertEqual(parsed["errors"], [])

        arm = _build_synthetic_elf64(
            machine=183,
            interpreter="/lib/ld-linux-aarch64.so.1",
            needed=["libc.so.6"],
        )
        arm_parsed = inventory.parse_elf_dynamic(arm)
        self.assertEqual(arm_parsed["machine"], "EM_AARCH64")
        self.assertEqual(arm_parsed["interpreter"], "/lib/ld-linux-aarch64.so.1")
        self.assertEqual(arm_parsed["errors"], [])

    def test_elf_invalid_rejected(self) -> None:
        with self.assertRaises(ValueError):
            inventory.parse_elf_dynamic(b"\x7fELF\x01\x01" + b"\x00" * 64)  # ELF32 rejected

    def test_classification_windows_vc_runtime_is_not_os_baseline(self) -> None:
        for dll in ("MSVCP140.dll", "VCRUNTIME140.dll", "VCRUNTIME140_1.dll", "CONCRT140.dll"):
            cls, _ = inventory.classify_dependency(self.policy, "windows-x64-gnu", dll)
            self.assertEqual(cls, "forbidden-ambient", f"{dll} must not be os-baseline")
            self.assertNotEqual(cls, "os-baseline")

        for dll in ("KERNEL32.dll", "ucrtbase.dll", "ws2_32.dll", "api-ms-win-crt-runtime-l1-1-0.dll"):
            cls, _ = inventory.classify_dependency(self.policy, "windows-x64-gnu", dll)
            self.assertEqual(cls, "os-baseline")

        cls_amb, _ = inventory.classify_dependency(self.policy, "windows-x64-gnu", "LLVM-C.dll")
        self.assertEqual(cls_amb, "forbidden-ambient")
        cls_priv, _ = inventory.classify_dependency(
            self.policy,
            "windows-x64-gnu",
            "LLVM-C.dll",
            actual_resolution=r"C:\agni\lib\agni\llvm\bin\LLVM-C.dll",
        )
        self.assertEqual(cls_priv, "private-bundled")
        cls_opt, _ = inventory.classify_dependency(
            self.policy, "windows-x64-gnu", "custom_plugin.dll", optional=True
        )
        self.assertEqual(cls_opt, "project-optional")

    def test_classification_linux_elf(self) -> None:
        self.assertEqual(
            inventory.classify_dependency(self.policy, "linux-x64", "libc.so.6")[0], "os-baseline"
        )
        self.assertEqual(
            inventory.classify_dependency(
                self.policy, "linux-x64", "/lib64/ld-linux-x86-64.so.2", kind="interp"
            )[0],
            "os-baseline",
        )
        self.assertEqual(
            inventory.classify_dependency(
                self.policy, "linux-x64", "/tmp/bad-ld.so", kind="interp"
            )[0],
            "forbidden-ambient",
        )
        self.assertEqual(
            inventory.classify_dependency(self.policy, "linux-x64", "libLLVM-23.so")[0],
            "forbidden-ambient",
        )
        self.assertEqual(
            inventory.classify_dependency(
                self.policy, "linux-x64", "$ORIGIN/../lib/agni/llvm/lib", kind="runpath"
            )[0],
            "private-bundled",
        )
        self.assertEqual(
            inventory.classify_dependency(
                self.policy, "linux-x64", "/home/builder/llvm/lib", kind="rpath"
            )[0],
            "forbidden-ambient",
        )

    def test_inventory_cli_generates_baseline_outputs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            pe_path = work / "agni.exe"
            pe_path.write_bytes(
                _build_synthetic_pe32_plus(
                    imports=["KERNEL32.dll", "MSVCP140.dll", "VCRUNTIME140.dll"],
                    delay_imports=["LLVM-C.dll"],
                )
            )
            out_dir = work / "baseline"
            res = subprocess.run(
                [
                    sys.executable,
                    "-IB",
                    str(SCRIPTS / "toolchain" / "inventory.py"),
                    "--out",
                    str(out_dir),
                    "--target",
                    "windows-x64",
                    "--binary",
                    str(pe_path),
                    "--mode",
                    "clean",
                ],
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            inputs = json.loads((out_dir / "inputs.json").read_text(encoding="utf-8"))
            self.assertEqual(inputs["schema"], 1)
            self.assertEqual(inputs["vendors"]["providerCount"], 11)
            self.assertEqual(inputs["vendors"]["archiveCount"], 12)
            self.assertEqual(len(inputs["inspectedBinaries"]), 1)
            self.assertEqual(inputs["inspectedBinaries"][0]["sha256"], hashlib.sha256(pe_path.read_bytes()).hexdigest())

            with (out_dir / "dependencies.csv").open(encoding="utf-8", newline="") as fh:
                reader = csv.DictReader(fh)
                self.assertEqual(tuple(reader.fieldnames or ()), inventory.CSV_COLUMNS)
                rows = list(reader)
            by_comp = {r["component"]: r for r in rows}
            self.assertEqual(by_comp["KERNEL32.dll"]["expected_resolution"], "os-baseline")
            self.assertEqual(by_comp["MSVCP140.dll"]["expected_resolution"], "forbidden-ambient")
            self.assertEqual(by_comp["VCRUNTIME140.dll"]["expected_resolution"], "forbidden-ambient")
            self.assertEqual(by_comp["LLVM-C.dll"]["operation"], "delay-load")
            self.assertEqual(by_comp["LLVM-C.dll"]["expected_resolution"], "forbidden-ambient")

            compat = (out_dir / "compatibility.md").read_text(encoding="utf-8")
            self.assertIn("MSVCP140.dll", compat)
            self.assertIn("VCRUNTIME140.dll", compat)


class TestBaselineProbe(unittest.TestCase):
    def _make_fake_run_cmd(self, *, run_exit_code: int = 42, build_exit_code: int = 0):
        def fake_run_cmd(cmd, *, cwd, env, timeout, trace_llvm=False):
            args = [str(c) for c in cmd]
            exe = Path(args[0])
            llvm_info = {"observed": False, "mapped": None, "method": "test-fake", "evidence": []}
            # Executing a built probe binary
            if exe.name.startswith(("math_dev", "math_release", "runtime_input", "math_llvm_o0", "math_auto_o0")):
                return subprocess.CompletedProcess(args, run_exit_code, stdout="", stderr=""), 1.0, llvm_info, None
            if "--version" in args:
                return subprocess.CompletedProcess(args, 0, stdout="agni 0.20.0\n", stderr=""), 1.0, llvm_info, None
            if "capabilities" in args:
                return (
                    subprocess.CompletedProcess(
                        args, 0, stdout=json.dumps({"component": "agni", "compiler": "agni"}), stderr=""
                    ),
                    1.0,
                    llvm_info,
                    None,
                )
            if "check" in args:
                return (
                    subprocess.CompletedProcess(args, 0, stdout=json.dumps({"diagnostics": []}), stderr=""),
                    1.0,
                    llvm_info,
                    None,
                )
            if "new" in args:
                proj = Path(args[-1])
                (proj / "src").mkdir(parents=True, exist_ok=True)
                (proj / "agni.toml").write_text('[package]\nname = "c_interop"\n', encoding="utf-8")
                return subprocess.CompletedProcess(args, 0, stdout="", stderr=""), 1.0, llvm_info, None
            if "bind-c" in args:
                out_idx = args.index("--out") + 1
                Path(args[out_idx]).write_text("pub fn native_add(a: i32, b: i32): i32;\n", encoding="utf-8")
                return subprocess.CompletedProcess(args, 0, stdout="", stderr=""), 1.0, llvm_info, None
            if "run" in args:
                return subprocess.CompletedProcess(args, run_exit_code, stdout="", stderr=""), 1.0, llvm_info, None
            if "build" in args:
                for env_name in baseline_probe.OVERRIDE_ENV_VARS:
                    val = env.get(env_name) if env else None
                    if val is not None and (not Path(val).is_absolute() or not Path(val).exists()):
                        msg = json.dumps({"diagnostics": [{"code": "E9000", "message": f"invalid {env_name}"}]})
                        return (
                            subprocess.CompletedProcess(args, 1, stdout=msg, stderr=f"E9000: {env_name}\n"),
                            1.0,
                            llvm_info,
                            None,
                        )
                out_idx = args.index("-o") + 1
                if build_exit_code == 0:
                    out_target = Path(args[out_idx])
                    if "--emit-obj" in args:
                        out_target.mkdir(parents=True, exist_ok=True)
                        (out_target / "main.obj").write_bytes(b"FAKE-OBJ")
                    else:
                        out_target.write_bytes(b"FAKE-BIN-" + out_target.name.encode("ascii"))
                return (
                    subprocess.CompletedProcess(args, build_exit_code, stdout=json.dumps({"diagnostics": []}), stderr=""),
                    1.0,
                    llvm_info,
                    None,
                )
            return subprocess.CompletedProcess(args, 1, stdout="", stderr=f"unexpected cmd: {args}"), 1.0, llvm_info, None

        os_environ_placeholder = "__never__"
        return fake_run_cmd

    def test_probes_schema_and_exit42_separation(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            fake_agni = work / "agni.exe"
            fake_agni.write_bytes(b"MZ" + b"\x00" * 64)
            out_dir = work / "out"

            with mock.patch.object(baseline_probe, "_run_cmd", side_effect=self._make_fake_run_cmd(run_exit_code=42)):
                report = baseline_probe.run_baseline_probes(
                    agni_path=fake_agni,
                    out_dir=out_dir,
                    mode="clean",
                    target="windows-x64",
                )

            probes_file = out_dir / "probes.json"
            self.assertTrue(probes_file.is_file())
            loaded = json.loads(probes_file.read_text(encoding="utf-8"))
            self.assertEqual(loaded["schema"], 1)
            self.assertEqual(loaded["mode"], "clean")
            self.assertEqual(loaded["target"], "windows-x64")
            self.assertEqual(loaded["agni"]["sha256"], hashlib.sha256(fake_agni.read_bytes()).hexdigest())
            self.assertEqual(loaded["summary"]["failed"], 0, loaded["probes"])
            self.assertEqual(report["summary"]["passed"], loaded["summary"]["total"])

            by_id = {p["id"]: p for p in loaded["probes"]}
            for pid in ("math_exit42_dev", "math_exit42_release", "runtime_input_exit42", "backend_llvm_o0", "backend_auto_o0"):
                p = by_id[pid]
                self.assertEqual(p["status"], "passed")
                self.assertEqual(p["buildExitCode"], 0)
                self.assertEqual(p["runExitCode"], 42)
                self.assertEqual(p["expectedRunExitCode"], 42)
                self.assertRegex(p["artifact"]["sha256"], r"^[0-9a-f]{64}$")
                self.assertIn("llvmMapped", p)

            # Verify E9000 override refusal checks for all 3 env vars x (relative, absent)
            for env_name in baseline_probe.OVERRIDE_ENV_VARS:
                for case in ("relative", "absent"):
                    ep = by_id[f"e9000_{env_name.lower()}_{case}"]
                    self.assertEqual(ep["status"], "passed")
                    self.assertEqual(ep["exitCode"], 1)

    def test_compiler_exit0_does_not_mask_wrong_program_exit(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            fake_agni = work / "agni.exe"
            fake_agni.write_bytes(b"MZ" + b"\x00" * 64)
            out_dir = work / "out"

            clean_env = {
                k: v for k, v in baseline_probe.os.environ.items() if k not in baseline_probe.OVERRIDE_ENV_VARS
            }
            with mock.patch.dict(baseline_probe.os.environ, clean_env, clear=True):
                with mock.patch.object(baseline_probe, "_run_cmd", side_effect=self._make_fake_run_cmd(run_exit_code=1)):
                    report = baseline_probe.run_baseline_probes(
                        agni_path=fake_agni,
                        out_dir=out_dir,
                        mode="provisioned",
                        target="windows-x64",
                    )

            by_id = {p["id"]: p for p in report["probes"]}
            math_dev = by_id["math_exit42_dev"]
            self.assertEqual(math_dev["buildExitCode"], 0)
            self.assertEqual(math_dev["runExitCode"], 1)
            self.assertEqual(math_dev["status"], "failed")

    def test_clean_linux_env_strips_loader_and_include_vars(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            with mock.patch.object(baseline_probe.sys, "platform", "linux"):
                with mock.patch.dict(
                    baseline_probe.os.environ,
                    {
                        "LD_LIBRARY_PATH": "/bad/lib",
                        "C_INCLUDE_PATH": "/bad/include",
                        "CPLUS_INCLUDE_PATH": "/bad/cxx-include",
                        "CPATH": "/bad/cpath",
                        "LIBRARY_PATH": "/bad/libpath",
                    },
                    clear=False,
                ):
                    env = baseline_probe._build_probe_env(Path(td), "clean", "linux-x64")
            for key in ("LD_LIBRARY_PATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "CPATH", "LIBRARY_PATH"):
                self.assertNotIn(key, env)
            self.assertEqual(env["PATH"], "/usr/bin:/bin")

    def test_ntstatus_dll_not_found_recorded_as_not_mapped(self) -> None:
        info = baseline_probe._observe_llvm_mapping(None, 0xC0000135)
        self.assertTrue(info["observed"])
        self.assertFalse(info["mapped"])
        self.assertEqual(info["method"], "ntstatus-dll-not-found")


if __name__ == "__main__":
    unittest.main()
