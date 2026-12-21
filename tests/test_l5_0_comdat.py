"""L5.0 tests: fast_x64 per-function COMDAT sections, /OPT:REF / --gc-sections, PE imports, and PDB lines."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


COMPILER = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("agni.exe")
WORK_ARG = Path(sys.argv[2]) if len(sys.argv) > 2 else None


def find_llvm_tool(name):
    found = shutil.which(name)
    if found:
        return found
    candidate = COMPILER.parent / (name + (".exe" if os.name == "nt" else ""))
    if candidate.is_file():
        return str(candidate)
    llvm_bin = Path(r"C:\Program Files\LLVM\bin") / (name + (".exe" if os.name == "nt" else ""))
    if llvm_bin.is_file():
        return str(llvm_bin)
    return None


class FastX64ComdatTests(unittest.TestCase):
    def setUp(self):
        if WORK_ARG is not None:
            WORK_ARG.mkdir(parents=True, exist_ok=True)
            td = tempfile.TemporaryDirectory(prefix="l5_0-", dir=WORK_ARG)
        else:
            td = tempfile.TemporaryDirectory(prefix="l5_0-")
        self.addCleanup(td.cleanup)
        self.root = Path(td.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
        )
        self.env.pop("AGNI_DAEMON", None)

    def build_and_run(self, source_text, name, extra_args=()):
        src = self.root / f"{name}.agni"
        exe = self.root / (name + (".exe" if os.name == "nt" else ""))
        src.write_text(source_text, encoding="utf-8")
        res = subprocess.run(
            [str(COMPILER), "build", str(src), "-o", str(exe), "--backend=fast",
             "--cache-root", str(self.root / "cache"), "--no-incremental", *extra_args],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        return exe, run

    def test_uuid_nil_size_and_zero_bcrypt_import(self):
        src = (
            "module main;\n"
            "import std::uuid::Uuid;\n"
            "fn main(): i32 {\n"
            "    let u = Uuid::nil();\n"
            "    return if (u.is_nil()) { 0 } else { 1 };\n"
            "}\n"
        )
        exe, run = self.build_and_run(src, "uuid_nil")
        self.assertEqual(run.returncode, 0, run.stderr)
        size = exe.stat().st_size
        self.assertLess(size, 250 * 1024, f"Uuid.nil() O0 exe too large: {size} bytes")
        if os.name == "nt":
            readobj = find_llvm_tool("llvm-readobj")
            self.assertIsNotNone(readobj, "llvm-readobj required on Windows")
            imp = subprocess.check_output([readobj, "--coff-imports", str(exe)], text=True)
            self.assertNotIn("bcrypt.dll", imp.lower(), imp)

    def test_dead_function_stripped_and_pdb_lines_valid(self):
        src = (
            "module main;\n"
            "@codegen::noinline fn dead_sibling_marker(x: i32): i32 {\n"
            "    let a = x + 11;\n"
            "    return a * 3;\n"
            "}\n"
            "@codegen::noinline fn live_leaf(x: i32): i32 {\n"
            "    return x + 1;\n"
            "}\n"
            "@codegen::noinline fn live_mid(x: i32): i32 {\n"
            "    return live_leaf(x) + 40;\n"
            "}\n"
            "fn main(): i32 {\n"
            "    return live_mid(1) - 42;\n"
            "}\n"
        )
        map_file = self.root / "dbg.map"
        env_saved = self.env.copy()
        self.env["AGNI_INTERNAL_LINK_MAP"] = str(map_file)
        try:
            exe, run = self.build_and_run(src, "dbg_multi", ("--debug=lines",))
        finally:
            self.env = env_saved
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertNotIn("dead_sibling_marker", map_file.read_text(encoding="utf-8", errors="replace"))
        if os.name == "nt":
            pdb = exe.with_suffix(".pdb")
            self.assertTrue(pdb.is_file(), f"missing {pdb}")
            pdbutil = find_llvm_tool("llvm-pdbutil")
            self.assertIsNotNone(pdbutil, "llvm-pdbutil required on Windows")
            lines_out = subprocess.check_output([pdbutil, "dump", "-l", str(pdb)], text=True)
            syms_out = subprocess.check_output([pdbutil, "dump", "-symbols", str(pdb)], text=True)
            self.assertIn("dbg_multi.agni", lines_out)
            self.assertIn("live_leaf", syms_out)
            self.assertIn("live_mid", syms_out)
            self.assertNotIn("dead_sibling_marker", syms_out)
            for ln in ("7 ", "10 ", "13 "):
                self.assertIn(ln, lines_out, lines_out)


if __name__ == "__main__":
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(FastX64ComdatTests)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)
