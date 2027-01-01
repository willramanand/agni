"""Unit tests for scripts/toolchain/stage_host_llvm.py."""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO_ROOT / "scripts" / "toolchain"))

import stage_host_llvm as stager  # noqa: E402


def _make_pe64(
    *,
    machine: int = 0x8664,
    imports: list[str] | None = None,
    delay_imports: list[str] | None = None,
    exports: list[str] | None = None,
) -> bytes:
    """Build a minimal valid PE32+ image with import, delay-import, and export tables."""
    imports = imports or []
    delay_imports = delay_imports or []
    exports = exports or []

    pe_off = 0x40
    opt_off = pe_off + 24
    opt_size = 240  # PE32+ with 16 data directories
    sec_off = opt_off + opt_size
    file_align = 0x200
    rva_base = 0x1000

    # Build .rdata content at rva_base.
    rdata = bytearray()

    def add_cstr(text: str) -> int:
        rva = rva_base + len(rdata)
        rdata.extend(text.encode("utf-8") + b"\x00")
        return rva

    def align4() -> None:
        while len(rdata) % 4 != 0:
            rdata.append(0)

    # Export directory
    exp_rva = 0
    exp_size = 0
    if exports:
        name_rvas = [add_cstr(sym) for sym in exports]
        align4()
        names_table_rva = rva_base + len(rdata)
        for nr in name_rvas:
            rdata.extend(struct.pack("<I", nr))
        exp_rva = rva_base + len(rdata)
        exp_dir = bytearray(40)
        struct.pack_into("<I", exp_dir, 20, len(exports))  # NumberOfFunctions
        struct.pack_into("<I", exp_dir, 24, len(exports))  # NumberOfNames
        struct.pack_into("<I", exp_dir, 32, names_table_rva)  # AddressOfNames
        rdata.extend(exp_dir)
        exp_size = 40

    # Import directory
    imp_rva = 0
    imp_size = 0
    if imports:
        dll_rvas = [add_cstr(d) for d in imports]
        align4()
        imp_rva = rva_base + len(rdata)
        for dr in dll_rvas:
            rdata.extend(struct.pack("<IIIII", 0, 0, 0, dr, 0))
        rdata.extend(b"\x00" * 20)
        imp_size = (len(imports) + 1) * 20

    # Delay-import directory
    dimp_rva = 0
    dimp_size = 0
    if delay_imports:
        ddll_rvas = [add_cstr(d) for d in delay_imports]
        align4()
        dimp_rva = rva_base + len(rdata)
        for dr in ddll_rvas:
            entry = bytearray(32)
            struct.pack_into("<II", entry, 0, 1, dr)
            rdata.extend(entry)
        rdata.extend(b"\x00" * 32)
        dimp_size = (len(delay_imports) + 1) * 32

    if not rdata:
        rdata.extend(b"\x00" * 16)

    raw_size = ((len(rdata) + file_align - 1) // file_align) * file_align
    buf = bytearray(file_align + raw_size)
    buf[0:2] = b"MZ"
    struct.pack_into("<I", buf, 60, pe_off)
    buf[pe_off:pe_off + 4] = b"PE\x00\x00"
    struct.pack_into("<HH", buf, pe_off + 4, machine, 1)
    struct.pack_into("<H", buf, pe_off + 20, opt_size)
    struct.pack_into("<H", buf, opt_off, 0x20B)  # PE32+
    struct.pack_into("<I", buf, opt_off + 108, 16)  # NumberOfRvaAndSizes
    dd_off = opt_off + 112
    struct.pack_into("<II", buf, dd_off + 0 * 8, exp_rva, exp_size)
    struct.pack_into("<II", buf, dd_off + 1 * 8, imp_rva, imp_size)
    struct.pack_into("<II", buf, dd_off + 13 * 8, dimp_rva, dimp_size)

    # Single .rdata section header
    buf[sec_off:sec_off + 8] = b".rdata\x00\x00"
    struct.pack_into("<IIII", buf, sec_off + 8, len(rdata), rva_base, raw_size, file_align)
    buf[file_align:file_align + len(rdata)] = rdata
    return bytes(buf)


def _make_elf64(
    *,
    machine: int = 62,
    interp: str | None = None,
    soname: str | None = None,
    needed: list[str] | None = None,
    rpath: str | None = None,
    runpath: str | None = None,
    exports: list[str] | None = None,
) -> bytes:
    """Build a minimal valid ELF64 LSB binary with PT_LOAD, PT_INTERP, PT_DYNAMIC, and SHT_DYNSYM."""
    needed = needed or []
    exports = exports or []

    ehdr_size = 64
    ph_count = 3 if interp else 2  # LOAD + DYNAMIC (+ optional INTERP)
    ph_off = ehdr_size
    ph_size = 56
    after_ph = ph_off + ph_count * ph_size

    # String table for .dynstr
    dynstr = bytearray(b"\x00")

    def add_str(s: str) -> int:
        idx = len(dynstr)
        dynstr.extend(s.encode("utf-8") + b"\x00")
        return idx

    needed_idx = [add_str(n) for n in needed]
    soname_idx = add_str(soname) if soname else None
    rpath_idx = add_str(rpath) if rpath else None
    runpath_idx = add_str(runpath) if runpath else None
    export_idx = [add_str(sym) for sym in exports]

    interp_bytes = (interp.encode("utf-8") + b"\x00") if interp else b""
    interp_off = after_ph
    dynstr_off = interp_off + len(interp_bytes)
    while dynstr_off % 8 != 0:
        dynstr_off += 1

    # .dynamic entries
    dyn_entries: list[tuple[int, int]] = [(5, dynstr_off)]  # DT_STRTAB (VA == offset)
    for idx in needed_idx:
        dyn_entries.append((1, idx))  # DT_NEEDED
    if soname_idx is not None:
        dyn_entries.append((14, soname_idx))  # DT_SONAME
    if rpath_idx is not None:
        dyn_entries.append((15, rpath_idx))  # DT_RPATH
    if runpath_idx is not None:
        dyn_entries.append((29, runpath_idx))  # DT_RUNPATH
    dyn_entries.append((0, 0))  # DT_NULL
    dyn_bytes = b"".join(struct.pack("<qQ", t, v) for t, v in dyn_entries)

    dyn_off = dynstr_off + len(dynstr)
    while dyn_off % 8 != 0:
        dyn_off += 1

    # .dynsym (symbol 0 = STN_UNDEF, rest = STB_GLOBAL in section 1)
    dynsym = bytearray(24)  # STN_UNDEF
    for idx in export_idx:
        # st_name(I), st_info(B)=STB_GLOBAL(1)<<4|STT_FUNC(2), st_other(B), st_shndx(H)=1, st_value(Q), st_size(Q)
        dynsym.extend(struct.pack("<IBBHQQ", idx, 0x12, 0, 1, 0x1000, 16))
    dynsym_off = dyn_off + len(dyn_bytes)
    while dynsym_off % 8 != 0:
        dynsym_off += 1

    sh_off = dynsym_off + len(dynsym)
    while sh_off % 8 != 0:
        sh_off += 1
    sh_count = 3  # NULL, .dynsym (1), .dynstr (2)
    total_size = sh_off + sh_count * 64

    buf = bytearray(total_size)
    # ELF header
    buf[0:4] = b"\x7fELF"
    buf[4] = 2  # ELFCLASS64
    buf[5] = 1  # ELFDATA2LSB
    buf[6] = 1  # EV_CURRENT
    struct.pack_into("<HHI", buf, 16, 3, machine, 1)  # ET_DYN
    struct.pack_into("<QQ", buf, 32, ph_off, sh_off)
    struct.pack_into("<HHHHHH", buf, 52, ehdr_size, ph_size, ph_count, 64, sh_count, 0)

    # Program headers: PT_LOAD covering full file with VA == offset
    struct.pack_into("<IIQQQQQQ", buf, ph_off, 1, 5, 0, 0, 0, total_size, total_size, 0x1000)
    struct.pack_into("<IIQQQQQQ", buf, ph_off + ph_size, 2, 6, dyn_off, dyn_off, dyn_off,
                     len(dyn_bytes), len(dyn_bytes), 8)
    if interp:
        struct.pack_into("<IIQQQQQQ", buf, ph_off + 2 * ph_size, 3, 4, interp_off, interp_off,
                         interp_off, len(interp_bytes), len(interp_bytes), 1)
        buf[interp_off:interp_off + len(interp_bytes)] = interp_bytes

    buf[dynstr_off:dynstr_off + len(dynstr)] = dynstr
    buf[dyn_off:dyn_off + len(dyn_bytes)] = dyn_bytes
    buf[dynsym_off:dynsym_off + len(dynsym)] = dynsym

    # Section headers: 0=NULL, 1=.dynsym (link=2), 2=.dynstr
    sh1 = sh_off + 64
    struct.pack_into("<IIQQQQIIQQ", buf, sh1, 0, 11, 2, dynsym_off, dynsym_off, len(dynsym), 2, 1, 8, 24)
    sh2 = sh_off + 128
    struct.pack_into("<IIQQQQIIQQ", buf, sh2, 0, 3, 2, dynstr_off, dynstr_off, len(dynstr), 0, 0, 1, 0)
    return bytes(buf)


def _populate_mock_linux_llvm(root: Path, *, llvm_exports: list[str], libclang_exports: list[str],
                              needed_clang: list[str] | None = None,
                              runpath_clang: str = "$ORIGIN/../lib",
                              interp: str = "/lib64/ld-linux-x86-64.so.2",
                              include_optional: bool = True) -> None:
    bin_dir = root / "bin"
    lib_dir = root / "lib"
    inc_dir = lib_dir / "clang" / "23" / "include"
    rt_dir = lib_dir / "clang" / "23" / "lib" / "x86_64-unknown-linux-gnu"
    bin_dir.mkdir(parents=True)
    inc_dir.mkdir(parents=True)
    rt_dir.mkdir(parents=True)

    (inc_dir / "stddef.h").write_text("/* stddef */\n", encoding="utf-8")
    (inc_dir / "stdint.h").write_text("/* stdint */\n", encoding="utf-8")
    (rt_dir / "libclang_rt.builtins.a").write_bytes(b"!<arch>\n")

    llvm_so = _make_elf64(machine=62, soname="libLLVM-23.so", needed=["libc.so.6", "libm.so.6"],
                          exports=llvm_exports)
    lc_so = _make_elf64(machine=62, soname="libclang.so", needed=["libLLVM-23.so", "libc.so.6"],
                        rpath="$ORIGIN", exports=libclang_exports)
    (lib_dir / "libLLVM-23.so").write_bytes(llvm_so)
    (lib_dir / "libclang.so").write_bytes(lc_so)

    tool_needed = needed_clang if needed_clang is not None else ["libLLVM-23.so", "libc.so.6"]
    for name in ("clang", "ld.lld", "lld-link", "llvm-ar"):
        exe = _make_elf64(machine=62, interp=interp, needed=tool_needed, runpath=runpath_clang)
        (bin_dir / name).write_bytes(exe)
    if include_optional:
        for name in ("llvm-symbolizer", "llvm-profdata", "llvm-cov"):
            (bin_dir / name).write_bytes(_make_elf64(machine=62, interp=interp, needed=["libc.so.6"],
                                                     runpath=runpath_clang))


class StageHostLlvmTests(unittest.TestCase):
    def test_parse_llvm_api_inc_real_file(self) -> None:
        symbols = stager.parse_llvm_api_symbols()
        self.assertIn("LLVMGetVersion", symbols)
        self.assertIn("LLVMContextCreate", symbols)
        self.assertIn("LLVMInitializeX86TargetInfo", symbols)
        self.assertIn("LLVMInitializeAArch64TargetInfo", symbols)
        self.assertIn("LLVMWriteBitcodeToMemoryBuffer", symbols)
        self.assertEqual(len(symbols), len(set(symbols)))
        self.assertGreater(len(symbols), 150)

    def test_parse_libclang_inc_real_file(self) -> None:
        symbols = stager.parse_libclang_symbols()
        self.assertIn("clang_createIndex", symbols)
        self.assertIn("clang_parseTranslationUnit2", symbols)
        self.assertIn("clang_getClangVersion", symbols)
        self.assertGreater(len(symbols), 50)

    def test_stage_linux_full_closure_and_manifests(self) -> None:
        llvm_syms = stager.parse_llvm_api_symbols()
        lc_syms = stager.parse_libclang_symbols()
        with tempfile.TemporaryDirectory() as tmp:
            tmp_p = Path(tmp)
            src = tmp_p / "llvm-src"
            stage = tmp_p / "stage"
            _populate_mock_linux_llvm(src, llvm_exports=llvm_syms, libclang_exports=lc_syms)

            result = stager.stage_host_llvm(
                stager.StageOptions(
                    llvm_root=src,
                    stage_dir=stage,
                    target="linux-x64",
                    pin_key="release",
                    build_id="testbuild01",
                    require_origin_rpath=True,
                )
            )

            # Multicall basenames preserved as real regular files (never symlinks).
            for name in ("clang", "ld.lld", "lld-link", "llvm-ar", "llvm-symbolizer"):
                p = stage / "lib" / "agni" / "llvm" / "bin" / name
                self.assertTrue(p.is_file(), f"missing {p}")
                self.assertFalse(p.is_symlink(), f"symlink forbidden: {p}")

            # Resource headers & compiler-rt staged.
            self.assertTrue((stage / "lib/agni/llvm/lib/clang/23/include/stddef.h").is_file())
            self.assertTrue((stage / "lib/agni/llvm/lib/clang/23/lib/x86_64-unknown-linux-gnu/libclang_rt.builtins.a").is_file())

            # Provenance JSON checks.
            prov = json.loads((stage / "lib/agni/llvm/provenance.json").read_text(encoding="utf-8"))
            self.assertEqual(prov["schema"], 1)
            self.assertEqual(prov["target"], "linux-x64")
            self.assertTrue(prov["exportedSymbols"]["llvm"]["verified"])
            self.assertEqual(prov["exportedSymbols"]["llvm"]["requiredCount"], len(llvm_syms))
            self.assertTrue(prov["exportedSymbols"]["libclang"]["verified"])
            self.assertGreater(prov["components"]["totalBytes"], 0)
            self.assertGreater(prov["components"]["resourceHeaders"], 0)
            self.assertGreater(prov["components"]["compilerRt"], 0)
            self.assertIn("lib/agni/llvm/bin/ld.lld", prov["dependencies"])
            self.assertEqual(
                prov["dependencies"]["lib/agni/llvm/bin/clang"]["classified"]["libLLVM-23.so"],
                "private-bundled",
            )

            # host-files.json checks.
            hf_path = stage / "host-files.json"
            hf = json.loads(hf_path.read_text(encoding="utf-8"))
            self.assertEqual(hf["schema"], 1)
            paths = [e["path"] for e in hf["files"]]
            self.assertEqual(paths, sorted(set(paths)))
            self.assertNotIn("host-files.json", paths)
            self.assertNotIn("toolchain.json", paths)
            self.assertIn("lib/agni/llvm/bin/ld.lld", paths)
            self.assertIn("lib/agni/llvm/bin/lld-link", paths)
            self.assertIn("lib/agni/llvm/bin/llvm-ar", paths)
            self.assertIn("lib/agni/llvm/provenance.json", paths)

            # toolchain.json checks.
            tc = json.loads((stage / "toolchain.json").read_text(encoding="utf-8"))
            self.assertEqual(tc["schema"], 1)
            self.assertEqual(tc["mode"], "bundled")
            self.assertEqual(tc["defaultProfile"], "linux-x64")
            self.assertEqual(tc["llvm"]["resourceDir"], "lib/agni/llvm/lib/clang/23")
            self.assertEqual(tc["tools"]["lldElf"], "lib/agni/llvm/bin/ld.lld")
            self.assertEqual(tc["tools"]["lldCoff"], "lib/agni/llvm/bin/lld-link")
            self.assertEqual(tc["tools"]["ar"], "lib/agni/llvm/bin/llvm-ar")
            hf_sha = hashlib.sha256(hf_path.read_bytes()).hexdigest()
            self.assertEqual(tc["inventory"]["sha256"], hf_sha)
            self.assertEqual(result["toolchain"]["id"], tc["id"])

    def test_missing_llvm_symbol_rejected(self) -> None:
        llvm_syms = stager.parse_llvm_api_symbols()[:-1]  # drop last symbol
        lc_syms = stager.parse_libclang_symbols()
        with tempfile.TemporaryDirectory() as tmp:
            tmp_p = Path(tmp)
            src = tmp_p / "llvm-src"
            stage = tmp_p / "stage"
            _populate_mock_linux_llvm(src, llvm_exports=llvm_syms, libclang_exports=lc_syms)
            with self.assertRaises(stager.StageError) as ctx:
                stager.stage_host_llvm(
                    stager.StageOptions(llvm_root=src, stage_dir=stage, target="linux-x64")
                )
            self.assertIn("missing 1 required export", str(ctx.exception))

    def test_missing_llvm_get_version_rejected(self) -> None:
        llvm_syms = [s for s in stager.parse_llvm_api_symbols() if s != "LLVMGetVersion"]
        lc_syms = stager.parse_libclang_symbols()
        with tempfile.TemporaryDirectory() as tmp:
            tmp_p = Path(tmp)
            src = tmp_p / "llvm-src"
            stage = tmp_p / "stage"
            _populate_mock_linux_llvm(src, llvm_exports=llvm_syms, libclang_exports=lc_syms)
            with self.assertRaises(stager.StageError) as ctx:
                stager.stage_host_llvm(
                    stager.StageOptions(llvm_root=src, stage_dir=stage, target="linux-x64")
                )
            self.assertIn("LLVMGetVersion", str(ctx.exception))

    def test_linux_unresolved_needed_and_host_rpath_rejected(self) -> None:
        llvm_syms = stager.parse_llvm_api_symbols()
        lc_syms = stager.parse_libclang_symbols()
        with tempfile.TemporaryDirectory() as tmp:
            tmp_p = Path(tmp)
            src = tmp_p / "llvm-src"
            stage = tmp_p / "stage"
            _populate_mock_linux_llvm(
                src,
                llvm_exports=llvm_syms,
                libclang_exports=lc_syms,
                needed_clang=["libLLVM-23.so", "libsecret-missing.so.1"],
                runpath_clang="/home/builder/llvm/lib",
            )
            with self.assertRaises(stager.StageError) as ctx:
                stager.stage_host_llvm(
                    stager.StageOptions(llvm_root=src, stage_dir=stage, target="linux-x64")
                )
            msg = str(ctx.exception)
            self.assertIn("libsecret-missing.so.1", msg)
            self.assertIn("/home/builder/llvm/lib", msg)

    def test_windows_pe_closure_and_vc_runtime_detection(self) -> None:
        llvm_syms = stager.parse_llvm_api_symbols()
        lc_syms = stager.parse_libclang_symbols()
        with tempfile.TemporaryDirectory() as tmp:
            tmp_p = Path(tmp)
            src = tmp_p / "llvm-win"
            bin_dir = src / "bin"
            inc_dir = src / "lib" / "clang" / "23" / "include"
            rt_dir = src / "lib" / "clang" / "23" / "lib" / "windows"
            bin_dir.mkdir(parents=True)
            inc_dir.mkdir(parents=True)
            rt_dir.mkdir(parents=True)
            (inc_dir / "stddef.h").write_text("/* stddef */\n", encoding="utf-8")
            (inc_dir / "stdint.h").write_text("/* stdint */\n", encoding="utf-8")
            (rt_dir / "clang_rt.builtins-x86_64.lib").write_bytes(b"!<arch>\n")

            (bin_dir / "LLVM-C.dll").write_bytes(
                _make_pe64(imports=["KERNEL32.dll"], delay_imports=["dbghelp.dll"], exports=llvm_syms)
            )
            (bin_dir / "libclang.dll").write_bytes(
                _make_pe64(imports=["KERNEL32.dll", "LLVM-C.dll"], exports=lc_syms)
            )
            for name in ("clang.exe", "lld-link.exe", "ld.lld.exe", "llvm-ar.exe"):
                (bin_dir / name).write_bytes(
                    _make_pe64(imports=["KERNEL32.dll", "ucrtbase.dll", "LLVM-C.dll"])
                )

            stage_ok = tmp_p / "stage-ok"
            stager.stage_host_llvm(
                stager.StageOptions(llvm_root=src, stage_dir=stage_ok, target="windows-x64", pin_key="local")
            )
            prov = json.loads((stage_ok / "lib/agni/llvm/provenance.json").read_text(encoding="utf-8"))
            self.assertEqual(prov["dependencies"]["lib/agni/llvm/bin/LLVM-C.dll"]["classified"]["dbghelp.dll"],
                             "os-baseline")
            self.assertEqual(prov["dependencies"]["lib/agni/llvm/bin/libclang.dll"]["classified"]["LLVM-C.dll"],
                             "private-bundled")

            # Inject VC runtime import -> must be rejected unless explicitly allowed.
            (bin_dir / "clang.exe").write_bytes(
                _make_pe64(imports=["KERNEL32.dll", "VCRUNTIME140.dll", "MSVCP140.dll"])
            )
            with self.assertRaises(stager.StageError) as ctx:
                stager.stage_host_llvm(
                    stager.StageOptions(llvm_root=src, stage_dir=tmp_p / "stage-bad",
                                        target="windows-x64", pin_key="local")
                )
            self.assertIn("VCRUNTIME140.dll", str(ctx.exception))
            self.assertIn("MSVCP140.dll", str(ctx.exception))

    def test_symlink_rejected_and_materialize_option(self) -> None:
        llvm_syms = stager.parse_llvm_api_symbols()
        lc_syms = stager.parse_libclang_symbols()
        with tempfile.TemporaryDirectory() as tmp:
            tmp_p = Path(tmp)
            src = tmp_p / "llvm-src"
            _populate_mock_linux_llvm(src, llvm_exports=llvm_syms, libclang_exports=lc_syms)
            lld_real = src / "bin" / "lld"
            ld_lld = src / "bin" / "ld.lld"
            lld_real.write_bytes(ld_lld.read_bytes())
            ld_lld.unlink()
            try:
                os.symlink(lld_real, ld_lld)
            except OSError:
                self.skipTest("OS does not permit creating symlinks without privilege")

            with self.assertRaises(stager.StageError) as ctx:
                stager.stage_host_llvm(
                    stager.StageOptions(llvm_root=src, stage_dir=tmp_p / "stage-reject", target="linux-x64")
                )
            self.assertIn("symlink", str(ctx.exception).lower())

            stage_mat = tmp_p / "stage-mat"
            stager.stage_host_llvm(
                stager.StageOptions(
                    llvm_root=src,
                    stage_dir=stage_mat,
                    target="linux-x64",
                    materialize_symlinks=True,
                )
            )
            staged_ld = stage_mat / "lib" / "agni" / "llvm" / "bin" / "ld.lld"
            self.assertTrue(staged_ld.is_file())
            self.assertFalse(staged_ld.is_symlink())

    def test_stale_destination_file_rejected(self) -> None:
        llvm_syms = stager.parse_llvm_api_symbols()
        lc_syms = stager.parse_libclang_symbols()
        with tempfile.TemporaryDirectory() as tmp:
            tmp_p = Path(tmp)
            src = tmp_p / "llvm-src"
            stage = tmp_p / "stage"
            _populate_mock_linux_llvm(src, llvm_exports=llvm_syms, libclang_exports=lc_syms)
            stale = stage / "lib" / "agni" / "llvm" / "bin" / "clang"
            stale.parent.mkdir(parents=True)
            stale.write_bytes(b"stale")
            with self.assertRaises(stager.StageError) as ctx:
                stager.stage_host_llvm(
                    stager.StageOptions(llvm_root=src, stage_dir=stage, target="linux-x64")
                )
            self.assertIn("refusing to overwrite", str(ctx.exception))

    def test_linux_soname_and_bin_name_do_not_satisfy_needed(self) -> None:
        llvm_syms = stager.parse_llvm_api_symbols()
        lc_syms = stager.parse_libclang_symbols()
        with tempfile.TemporaryDirectory() as tmp:
            tmp_p = Path(tmp)
            src = tmp_p / "llvm-src"
            stage = tmp_p / "stage"
            _populate_mock_linux_llvm(
                src,
                llvm_exports=llvm_syms,
                libclang_exports=lc_syms,
                needed_clang=["libLLVM-23.so", "ld.lld", "libspoofed.so.1"],
            )
            # Spoof DT_SONAME on libclang.so (not matching its filename libclang.so).
            lc_spoof = _make_elf64(
                machine=62,
                soname="libspoofed.so.1",
                needed=["libLLVM-23.so", "libc.so.6"],
                rpath="$ORIGIN",
                exports=lc_syms,
            )
            (src / "lib" / "libclang.so").write_bytes(lc_spoof)
            with self.assertRaises(stager.StageError) as ctx:
                stager.stage_host_llvm(
                    stager.StageOptions(llvm_root=src, stage_dir=stage, target="linux-x64")
                )
            msg = str(ctx.exception)
            self.assertIn("ld.lld", msg)
            self.assertIn("libspoofed.so.1", msg)


if __name__ == "__main__":
    unittest.main()
