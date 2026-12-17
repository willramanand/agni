"""L4.7: Cross-package inlining A4 (loop-hot copies, depth 1, fair pool) & A5 (per-fn copy keys).

Usage:
  python -I tests/test_l4_7_xpkg_inline.py [<agnic>] [<work_dir>]
"""
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def find_agnic(explicit=None):
    if explicit:
        return Path(explicit).resolve()
    for cand in (
        REPO / "build-release" / f"agnic{EXE}",
        REPO / "build" / f"agnic{EXE}",
        REPO / "build" / "Release" / f"agnic{EXE}",
    ):
        if cand.is_file():
            return cand
    raise RuntimeError("agnic binary not found")


def find_agni(agnic):
    cand = agnic.parent / f"agni{EXE}"
    if cand.is_file():
        return cand
    raise RuntimeError(f"agni binary not found beside {agnic}")


def find_llvm_nm(agnic):
    for name in ("llvm-nm.exe", "llvm-nm"):
        hit = shutil.which(name)
        if hit:
            return hit
    for tool_dir in (
        REPO / "build-release",
        Path("C:/Program Files/LLVM/bin"),
        Path("C:/LLVM/bin"),
    ):
        cand = tool_dir / f"llvm-nm{EXE}"
        if cand.is_file():
            return str(cand)
    # Try finding next to clang++ in PATH
    clang = shutil.which("clang++") or shutil.which("clang")
    if clang:
        cand = Path(clang).resolve().parent / f"llvm-nm{EXE}"
        if cand.is_file():
            return str(cand)
    raise RuntimeError("llvm-nm not found")


def run_cmd(cmd, cwd, check=True):
    env = os.environ.copy()
    env["AGNI_STD_CACHE"] = "off"
    env["AGNI_DAEMON"] = "0"
    env["CRUX_DAEMON"] = "0"
    proc = subprocess.run(
        [str(x) for x in cmd],
        cwd=str(cwd),
        env=env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=180,
    )
    if check and proc.returncode != 0:
        raise AssertionError(
            f"command failed ({proc.returncode}): {' '.join(map(str, cmd))}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        )
    return proc


def undefined_in_defining_obj(nm, objects_dir, defined_suffix):
    undefined = None
    for obj in sorted(objects_dir.glob("*.o")):
        out = subprocess.run(
            [nm, str(obj)],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=60,
        ).stdout
        rows = [line.split() for line in out.splitlines()]
        if any(len(r) == 3 and r[1] in "Tt" and r[2].endswith(defined_suffix) for r in rows):
            assert undefined is None, f"two objects define {defined_suffix}"
            undefined = [r[1] for r in rows if len(r) == 2 and r[0] == "U"]
    assert undefined is not None, f"no object defines {defined_suffix}"
    return undefined


def make_pkg_project(root, name, dep_code, main_code):
    proj = root / name
    pa = root / f"{name}_pa"
    (pa / "src").mkdir(parents=True, exist_ok=True)
    (pa / "agni.toml").write_text(
        f'[package]\nname = "pa"\nversion = "0.1.0"\n', encoding="utf-8"
    )
    (pa / "src" / "lib.agni").write_text("module lib;\n" + dep_code, encoding="utf-8")

    (proj / "src").mkdir(parents=True, exist_ok=True)
    (proj / "agni.toml").write_text(
        f'[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\npa = {{ path = "../{pa.name}" }}\n',
        encoding="utf-8",
    )
    (proj / "src" / "main.agni").write_text("module main;\n" + main_code, encoding="utf-8")
    return proj, pa


def scan_mix_source(fn_name="scan_mix"):
    return (
        f"pub fn {fn_name}(data: Slice<u8>, seed: u64): u64 {{\n"
        "    var h: u64 = seed ^ 0xcbf29ce484222325;\n"
        "    var digits: u64 = 0;\n"
        "    var spaces: u64 = 0;\n"
        "    var i: usize = 0;\n"
        "    let n = data.len();\n"
        "    while (i < n) {\n"
        "        let b = data[i];\n"
        "        if (b >= 0x30 && b <= 0x39) {\n"
        "            digits += 1;\n"
        "            h = (h ^ (b as u64)) *% 0x100000001b3;\n"
        "        } else if (b == 0x20 || b == 0x09) {\n"
        "            spaces += 1;\n"
        "            h = h ^ (h >> 29);\n"
        "        } else if (b >= 0x41 && b <= 0x5A) {\n"
        "            h = (h ^ ((b | 0x20) as u64)) *% 0x100000001b3;\n"
        "        } else {\n"
        "            h = (h ^ (b as u64)) *% 0x9E3779B97F4A7C15;\n"
        "        }\n"
        "        i += 1;\n"
        "    }\n"
        "    h = h ^ (digits << 32) ^ spaces;\n"
        "    h = h ^ (h >> 33);\n"
        "    h = h *% 0xff51afd7ed558ccd;\n"
        "    h = h ^ (h >> 33);\n"
        "    return h;\n"
        "}\n"
    )


def test_a4_loop_hot_depth1_and_fair_pool(agni, nm, work):
    # 1. Dep loop helper (~800 B) is copied when called in loop, external when called outside loop.
    # 2. Depth-1 limit: outer_hot (loop-called, ~320 B) copies into main, while its >192 B dep callee inner_warm stays external.
    # 3. Fair hot_pool + tiny exemption: several ~1.7 KB loop-hot dep helpers do NOT starve std::hash::SipHash13.
    dep_code = (
        scan_mix_source("scan_mix")
        + "pub fn inner_warm(x: u64): u64 {\n"
        + "    var h: u64 = x ^ 0x9E3779B97F4A7C15;\n"
        + "".join(f"    h = (h ^ (h >> {7 + k})) *% 0x100000001b3;\n" for k in range(6))
        + "    return h;\n}\n"
        + "pub fn outer_hot(x: u64): u64 {\n"
        + "    var v = x ^ 0xbf58476d1ce4e5b9;\n"
        + "    v = (v ^ (v >> 27)) *% 0x94d049bb133111eb;\n"
        + "    return inner_warm(v) ^ (v >> 31);\n}\n"
        + "pub fn tiny_rotl(x: u64): u64 {\n    return (x << 13) | (x >> 51);\n}\n"
    )
    assert 700 < len(scan_mix_source("scan_mix")) <= 2048
    main_code = (
        "import pa;\n"
        "import std::collection::ArrayList;\n"
        "import std::hash::SipHash13;\n"
        "import std::hint;\n"
        "@codegen::noinline\n"
        "fn probe_loop(buf: Slice<u8>): u64 {\n"
        "    var h: u64 = 0;\n"
        "    var i: usize = 0;\n"
        "    while (i < 64) {\n"
        "        h = h ^ pa::scan_mix(buf, h) ^ pa::outer_hot(h);\n"
        "        i += 1;\n"
        "    }\n"
        "    var sip = SipHash13.new();\n"
        "    sip.write(buf);\n"
        "    return h ^ sip.finish() ^ pa::tiny_rotl(h);\n"
        "}\n"
        "@codegen::noinline\n"
        "fn probe_cold(buf: Slice<u8>): u64 {\n"
        "    return pa::scan_mix(buf, 99);\n"
        "}\n"
        "fn main(): i32 {\n"
        "    var buf = ArrayList<u8>.new();\n"
        "    var k: u8 = 0;\n"
        "    while (k < 32) { buf.push(k); k += 1; }\n"
        "    let s = buf.as_slice();\n"
        "    if (probe_loop(hint::black_box(s)) == probe_cold(hint::black_box(s))) {\n"
        "        return 1;\n"
        "    }\n"
        "    return 0;\n"
        "}\n"
    )
    proj, _ = make_pkg_project(work, "loop_hot", dep_code, main_code)
    run_cmd([agni, "build", "--manifest-path", proj / "agni.toml", "--offline", "--release"], cwd=proj)
    objs = proj / ".agni" / "compiler" / "objects"

    undef_loop = undefined_in_defining_obj(nm, objs, "main$probe_loop")
    assert not [s for s in undef_loop if s.endswith("$scan_mix")], f"loop helper stayed external: {undef_loop}"
    assert not [s for s in undef_loop if s.endswith("$outer_hot")], f"outer_hot stayed external: {undef_loop}"
    assert not [s for s in undef_loop if "std.hash$" in s], f"std.hash starved: {undef_loop}"
    assert not [s for s in undef_loop if s.endswith("$tiny_rotl")], f"tiny_rotl starved: {undef_loop}"
    assert [s for s in undef_loop if s.endswith("$inner_warm")], (
        f"depth-1 rule violated (inner_warm should stay external): {undef_loop}"
    )

    # Separate project calling scan_mix ONLY outside loops keeps it external (> 192 B dep cap).
    cold_main = (
        "import pa;\n"
        "import std::collection::ArrayList;\n"
        "import std::hint;\n"
        "@codegen::noinline\n"
        "fn probe_cold(buf: Slice<u8>): u64 {\n"
        "    return pa::scan_mix(buf, 99);\n"
        "}\n"
        "fn main(): i32 {\n"
        "    var buf = ArrayList<u8>.new();\n"
        "    var k: u8 = 0;\n"
        "    while (k < 16) { buf.push(k); k += 1; }\n"
        "    if (probe_cold(hint::black_box(buf.as_slice())) == 0) { return 1; }\n"
        "    return 0;\n"
        "}\n"
    )
    proj_cold, _ = make_pkg_project(work, "cold_only", scan_mix_source("scan_mix"), cold_main)
    run_cmd([agni, "build", "--manifest-path", proj_cold / "agni.toml", "--offline", "--release"], cwd=proj_cold)
    undef_cold = undefined_in_defining_obj(nm, proj_cold / ".agni" / "compiler" / "objects", "main$probe_cold")
    assert [s for s in undef_cold if s.endswith("$scan_mix")], f"non-loop >192B dep fn unexpectedly copied: {undef_cold}"


def test_a5_per_fn_copy_keys_and_loop_shrink(agni, nm, work, newline):
    def pa_source(copied_val, uncopied_val, shrinkable_extra_lines=0):
        extra = "".join(f"    x = x ^ {k};\n" for k in range(shrinkable_extra_lines))
        return (
            f"pub fn copied_small(v: i32): i32 {{\n    return v + {copied_val};\n}}\n"
            f"pub fn shrinkable(seed: u64): u64 {{\n    var x: u64 = seed + 1;\n{extra}    return x;\n}}\n"
            f"@codegen::noinline\n"
            f"pub fn unrelated_big(v: i32): i32 {{\n    return v * 3 + {uncopied_val};\n}}\n"
        )

    main_code = (
        "import pa;\n"
        "import std::hint;\n"
        "@codegen::noinline\n"
        "fn use_copied(): i32 {\n"
        "    var sum: u64 = 0;\n"
        "    var i: u64 = 0;\n"
        "    while (i < 4) {\n"
        "        sum += pa::shrinkable(hint::black_box(i));\n"
        "        i += 1;\n"
        "    }\n"
        "    return pa::copied_small(10) + (sum as i32);\n"
        "}\n"
        "fn main(): i32 {\n"
        "    return use_copied() + pa::unrelated_big(1) - 10;\n"
        "}\n"
    )
    # The copy budget uses source bytes. Keep the large body over 2048 even with LF.
    large_body_lines = 160
    proj, pa = make_pkg_project(work, "per_fn_keys", pa_source(5, 100, large_body_lines), main_code)
    timings = work / "per_fn_timings.json"
    lib_cx = pa / "src" / "lib.agni"

    def write_lib(path, copied_val, uncopied_val, shrink_lines):
        source = "module lib;\n" + pa_source(copied_val, uncopied_val, shrink_lines)
        path.write_bytes(source.replace("\n", newline).encode("utf-8"))
        # function_source_bytes counts declaration_start through the closing brace.
        data = path.read_bytes()
        start = data.index(b"pub fn shrinkable")
        size = data.index(b"}", start) + 1 - start
        if shrink_lines == large_body_lines:
            assert size > 2048, (newline, size)
        else:
            assert 192 < size <= 2048, (newline, size)

    def build(copied_val, uncopied_val, shrink_lines):
        write_lib(lib_cx, copied_val, uncopied_val, shrink_lines)
        run_cmd(
            [
                agni,
                "build",
                "--manifest-path",
                proj / "agni.toml",
                "--offline",
                "--release",
                "--timings",
                timings,
            ],
            cwd=proj,
        )
        counters = json.loads(timings.read_text(encoding="utf-8"))["counters"]
        exe = proj / ".agni" / "build" / "release" / f"app{EXE}"
        rc = subprocess.run([str(exe)], cwd=proj, check=False, timeout=30).returncode
        return rc, counters["cgus_built"], counters["cgus_reused"]

    # 1. Cold build (shrinkable > 2048 B -> external call in main)
    rc1, built1, _ = build(5, 100, large_body_lines)
    assert built1 >= 2
    undef1 = undefined_in_defining_obj(nm, proj / ".agni" / "compiler" / "objects", "main$use_copied")
    assert [s for s in undef1 if s.endswith("$shrinkable")], f"huge shrinkable unexpectedly copied: {undef1}"

    # 2. Edit uncopied unrelated_big (same line count): ONLY pa CGU rebuilds; main CGU MUST be reused!
    rc2, built2, reused2 = build(5, 107, large_body_lines)
    assert built2 == 1, f"expected only pa CGU rebuild on unrelated_big edit, got built={built2}"
    assert reused2 >= 1 and rc2 == rc1 + 7

    # 3. Edit copied_small: both pa and main rebuild, and runtime matches clean output.
    rc3, built3, _ = build(8, 107, large_body_lines)
    assert built3 >= 2
    assert rc3 == rc2 + 3

    # 4. Shrink shrinkable from >2048 B down to <=2048 B: loop-hot copy_key transitions call -> copy!
    objs_dir = proj / ".agni" / "compiler" / "objects"
    before_step4 = set(objs_dir.glob("*.o"))
    rc4, built4, _ = build(8, 107, 15)
    assert built4 >= 2
    new_step4 = sorted(set(objs_dir.glob("*.o")) - before_step4)
    assert new_step4, "expected step 4 to write rebuilt CGU objects"
    main_obj = None
    for obj in new_step4:
        listed = subprocess.run([nm, str(obj)], capture_output=True, text=True, timeout=60).stdout
        rows = [line.split() for line in listed.splitlines()]
        if any(len(r) == 3 and r[1] in "Tt" and r[2].endswith("main$use_copied") for r in rows):
            main_obj = [r[1] for r in rows if len(r) == 2 and r[0] == "U"]
            break
    assert main_obj is not None, "expected step 4 to rebuild main CGU defining main$use_copied"
    assert not [s for s in main_obj if s.endswith("$shrinkable")], (
        f"shrunk loop-hot callee stayed external instead of rebuilding main: {main_obj}"
    )

    # Parity check vs clean build
    clean_proj, clean_pa = make_pkg_project(work, "per_fn_clean", pa_source(8, 107, 15), main_code)
    write_lib(clean_pa / "src" / "lib.agni", 8, 107, 15)
    run_cmd([agni, "build", "--manifest-path", clean_proj / "agni.toml", "--offline", "--release"], cwd=clean_proj)
    clean_exe = clean_proj / ".agni" / "build" / "release" / f"app{EXE}"
    clean_rc = subprocess.run([str(clean_exe)], cwd=clean_proj, check=False, timeout=30).returncode
    assert rc4 == clean_rc, f"incremental ({rc4}) != clean ({clean_rc})"


def main():
    explicit = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None
    work_arg = sys.argv[2] if len(sys.argv) > 2 else None
    agnic = find_agnic(explicit)
    agni = find_agni(agnic)
    nm = find_llvm_nm(agnic)
    work = Path(work_arg).resolve() if work_arg else (REPO / "build-release" / "test-l4-7-work")
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True, exist_ok=True)

    test_a4_loop_hot_depth1_and_fair_pool(agni, nm, work)
    for label, newline in (("lf", "\n"), ("crlf", "\r\n")):
        test_a5_per_fn_copy_keys_and_loop_shrink(agni, nm, work / label, newline)
    print("TESTS: OK (L4.7 xpkg inline A4/A5)")


if __name__ == "__main__":
    main()
