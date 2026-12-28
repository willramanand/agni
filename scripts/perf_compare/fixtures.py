"""Cross-language benchmark fixture generators and independent semantic oracles."""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
import sys

from .config import sha256_tree

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT / "scripts") not in sys.path:
    sys.path.insert(0, str(ROOT / "scripts"))
import gen_project  # noqa: E402


@dataclass(frozen=True)
class FlatSpec:
    modules: int
    fns_per_module: int = 20
    middle_module: int = 0
    middle_fn: int = 10

    def __post_init__(self) -> None:
        if self.modules <= 0 or self.fns_per_module <= 0:
            raise ValueError("FlatSpec dimensions must be positive")


def flat_spec(modules: int) -> FlatSpec:
    return FlatSpec(modules=modules, fns_per_module=20, middle_module=modules // 2, middle_fn=10)


def _eval_flat_fn(mod_idx: int, fn_idx: int, salt: int, is_target: bool) -> int:
    base = (mod_idx * 31 + fn_idx * 7 + (salt if is_target else 3)) & 0x7FFF
    acc = 0
    for k in range(8):
        v = (base + k * 5) & 0x7FFF
        tag = (v + k) % 3
        if tag == 0:
            acc = (acc + v * 3 + 1) & 0x3FFFFFFF
        elif tag == 1:
            acc = (acc + v * 2 + 7) & 0x3FFFFFFF
        else:
            acc = (acc + v + 13) & 0x3FFFFFFF
    return acc & 0x3FFFFFFF


def flat_expected_checksum(spec: FlatSpec, salt: int) -> int:
    total = 0
    for m in range(spec.modules):
        for f in range(spec.fns_per_module):
            total = (total + _eval_flat_fn(m, f, salt, m == spec.middle_module and f == spec.middle_fn)) & 0x3FFFFFFF
    return total


def flat_expected_token(spec: FlatSpec, salt: int) -> str:
    return f"FLAT_OK:{spec.modules}:{flat_expected_checksum(spec, salt)}"


def _render_flat_agni_module(spec: FlatSpec, m: int, salt: int) -> str:
    lines = [
        f"module m{m:03d};",
        "enum Mode { a { val: i32, }, b { val: i32, }, c { val: i32, }, }",
        "struct LocalData { seed: i32; }",
    ]
    for f in range(spec.fns_per_module):
        c = salt if (m == spec.middle_module and f == spec.middle_fn) else 3
        lines.append(
            f"fn work_{f:02d}(): i32 {{\n"
            f"    let d = LocalData {{ seed: ({m * 31 + f * 7} + {c}) & 0x7FFF }};\n"
            f"    var arr: i32[8] = [0; 8];\n"
            f"    var k: i32 = 0;\n"
            f"    while (k < 8) {{\n"
            f"        arr[k as usize] = (d.seed + k * 5) & 0x7FFF;\n"
            f"        k += 1;\n"
            f"    }}\n"
            f"    var acc: i32 = 0;\n"
            f"    k = 0;\n"
            f"    while (k < 8) {{\n"
            f"        let v = arr[k as usize];\n"
            f"        let tag = (v + k) % 3;\n"
            f"        let mode = if (tag == 0) {{ Mode::a {{ val: v }} }} else if (tag == 1) {{ Mode::b {{ val: v }} }} else {{ Mode::c {{ val: v }} }};\n"
            f"        let step = match mode {{ .a {{ val }} => val * 3 + 1, .b {{ val }} => val * 2 + 7, .c {{ val }} => val + 13, }};\n"
            f"        acc = (acc + step) & 0x3FFFFFFF;\n"
            f"        k += 1;\n"
            f"    }}\n"
            f"    return acc;\n"
            f"}}\n"
        )
    lines.append(
        "pub fn sum_mod(): i32 {\n"
        "    var total: i32 = 0;\n"
        + "".join(f"    total = (total + work_{f:02d}()) & 0x3FFFFFFF;\n" for f in range(spec.fns_per_module))
        + "    return total;\n}\n"
    )
    return "\n".join(lines)


def edit_flat_agni(spec: FlatSpec, out_dir: Path, salt: int) -> None:
    """Mutates ONLY the single middle module file (leaving all other modules' mtimes intact)."""
    target = out_dir / "src" / f"m{spec.middle_module:03d}.agni"
    target.write_text(_render_flat_agni_module(spec, spec.middle_module, salt), encoding="utf-8")


def generate_flat_agni(spec: FlatSpec, out_dir: Path, salt: int = 0) -> dict[str, str]:
    """Generates a flat N-module Agni package matching I01.3 with full output token."""
    src_dir = out_dir / "src"
    src_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "agni.toml").write_text(
        f'[package]\nname = "flat_{spec.modules}"\nversion = "0.1.0"\n',
        encoding="utf-8",
    )
    for m in range(spec.modules):
        (src_dir / f"m{m:03d}.agni").write_text(_render_flat_agni_module(spec, m, salt), encoding="utf-8")

    main_lines = ["module main;", "import std::io;"]
    for m in range(spec.modules):
        main_lines.append(f"import m{m:03d};")
    main_lines.append("fn main(): i32 {")
    main_lines.append("    var total: i32 = 0;")
    for m in range(spec.modules):
        main_lines.append(f"    total = (total + m{m:03d}::sum_mod()) & 0x3FFFFFFF;")
    main_lines.append(f'    discard io::println($"FLAT_OK:{spec.modules}:{{total}}");')
    main_lines.append("    return 0;")
    main_lines.append("}")
    (src_dir / "main.agni").write_text("\n".join(main_lines) + "\n", encoding="utf-8")
    return {
        "target_file": f"src/m{spec.middle_module:03d}.agni",
        "expected_token": flat_expected_token(spec, salt),
        "tree_digest": sha256_tree(out_dir),
    }


def generate_flat_rust(spec: FlatSpec, out_dir: Path, salt: int = 0) -> dict[str, str]:
    src_dir = out_dir / "src"
    src_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "Cargo.toml").write_text(
        f'[package]\nname = "flat_{spec.modules}"\nversion = "0.1.0"\nedition = "2021"\n\n'
        '[profile.dev]\nopt-level = 0\ndebug = 0\n\n'
        '[profile.release]\nopt-level = 2\ndebug = 0\n',
        encoding="utf-8",
    )
    for m in range(spec.modules):
        lines = [
            "#[derive(Copy, Clone)] enum Mode { A(i32), B(i32), C(i32) }",
            "#[derive(Copy, Clone)] struct LocalData { seed: i32 }",
        ]
        for f in range(spec.fns_per_module):
            c = salt if (m == spec.middle_module and f == spec.middle_fn) else 3
            lines.append(
                f"fn work_{f:02d}() -> i32 {{\n"
                f"    let d = LocalData {{ seed: ({m * 31 + f * 7} + {c}) & 0x7FFF }};\n"
                f"    let mut arr = [0i32; 8];\n"
                f"    for k in 0..8 {{ arr[k] = (d.seed + (k as i32) * 5) & 0x7FFF; }}\n"
                f"    let mut acc: i32 = 0;\n"
                f"    for k in 0..8 {{\n"
                f"        let v = arr[k];\n"
                f"        let mode = match (v + k as i32) % 3 {{ 0 => Mode::A(v), 1 => Mode::B(v), _ => Mode::C(v) }};\n"
                f"        let step = match mode {{ Mode::A(val) => val * 3 + 1, Mode::B(val) => val * 2 + 7, Mode::C(val) => val + 13 }};\n"
                f"        acc = (acc + step) & 0x3FFFFFFF;\n"
                f"    }}\n"
                f"    acc\n"
                f"}}\n"
            )
        lines.append(
            "pub fn sum_mod() -> i32 {\n    let mut total: i32 = 0;\n"
            + "".join(f"    total = (total + work_{f:02d}()) & 0x3FFFFFFF;\n" for f in range(spec.fns_per_module))
            + "    total\n}\n"
        )
        (src_dir / f"m{m:03d}.rs").write_text("\n".join(lines), encoding="utf-8")

    main_lines = [f"mod m{m:03d};" for m in range(spec.modules)]
    main_lines.append("fn main() {")
    main_lines.append("    let mut total: i32 = 0;")
    for m in range(spec.modules):
        main_lines.append(f"    total = (total + m{m:03d}::sum_mod()) & 0x3FFFFFFF;")
    main_lines.append(f'    println!("FLAT_OK:{spec.modules}:{{}}", total);')
    main_lines.append("}")
    (src_dir / "main.rs").write_text("\n".join(main_lines) + "\n", encoding="utf-8")
    return {
        "target_file": f"src/m{spec.middle_module:03d}.rs",
        "expected_token": flat_expected_token(spec, salt),
        "tree_digest": sha256_tree(out_dir),
    }


def generate_flat_cpp(spec: FlatSpec, out_dir: Path, salt: int = 0, *, checked: bool = True) -> dict[str, str]:
    src_dir = out_dir / "src"
    src_dir.mkdir(parents=True, exist_ok=True)
    header = (
        "#pragma once\n#include <cstdint>\n#include <cstdlib>\n"
        "inline int32_t chk_add(int32_t a, int32_t b) {\n"
        + ("    int32_t out = 0; if (__builtin_add_overflow(a, b, &out)) std::abort(); return out;\n" if checked else "    return a + b;\n")
        + "}\n"
        "inline int32_t chk_mul(int32_t a, int32_t b) {\n"
        + ("    int32_t out = 0; if (__builtin_mul_overflow(a, b, &out)) std::abort(); return out;\n" if checked else "    return a * b;\n")
        + "}\n"
    )
    (src_dir / "common.hpp").write_text(header, encoding="utf-8")
    for m in range(spec.modules):
        lines = [
            '#include "common.hpp"',
            "namespace {",
            "struct LocalData { int32_t seed; };",
            "struct Mode { int tag; int32_t val; };",
        ]
        for f in range(spec.fns_per_module):
            c = salt if (m == spec.middle_module and f == spec.middle_fn) else 3
            lines.append(
                f"int32_t work_{f:02d}() {{\n"
                f"    LocalData d{{ chk_add({m * 31 + f * 7}, {c}) & 0x7FFF }};\n"
                f"    int32_t arr[8] = {{}};\n"
                f"    for (int32_t k = 0; k < 8; ++k) arr[k] = chk_add(d.seed, chk_mul(k, 5)) & 0x7FFF;\n"
                f"    int32_t acc = 0;\n"
                f"    for (int32_t k = 0; k < 8; ++k) {{\n"
                f"        int32_t v = arr[k];\n"
                f"        int tag = chk_add(v, k) % 3;\n"
                f"        Mode mode{{ tag, v }};\n"
                f"        int32_t step = (mode.tag == 0) ? chk_add(chk_mul(mode.val, 3), 1) : (mode.tag == 1) ? chk_add(chk_mul(mode.val, 2), 7) : chk_add(mode.val, 13);\n"
                f"        acc = chk_add(acc, step) & 0x3FFFFFFF;\n"
                f"    }}\n"
                f"    return acc;\n"
                f"}}\n"
            )
        lines.append("} // namespace")
        lines.append(
            f"int32_t sum_mod_{m:03d}() {{\n    int32_t total = 0;\n"
            + "".join(f"    total = chk_add(total, work_{f:02d}()) & 0x3FFFFFFF;\n" for f in range(spec.fns_per_module))
            + "    return total;\n}\n"
        )
        (src_dir / f"m{m:03d}.cpp").write_text("\n".join(lines), encoding="utf-8")

    main_lines = ['#include "common.hpp"', "#include <cstdio>"]
    for m in range(spec.modules):
        main_lines.append(f"int32_t sum_mod_{m:03d}();")
    main_lines.append("int main() {")
    main_lines.append("    int32_t total = 0;")
    for m in range(spec.modules):
        main_lines.append(f"    total = chk_add(total, sum_mod_{m:03d}()) & 0x3FFFFFFF;")
    main_lines.append(f'    std::printf("FLAT_OK:{spec.modules}:%d\\n", total);')
    main_lines.append("    return 0;")
    main_lines.append("}")
    (src_dir / "main.cpp").write_text("\n".join(main_lines) + "\n", encoding="utf-8")
    return {
        "target_file": f"src/m{spec.middle_module:03d}.cpp",
        "expected_token": flat_expected_token(spec, salt),
        "tree_digest": sha256_tree(out_dir),
    }


def generate_classic_agni(size: str, out_dir: Path, *, seed: int = 1, edit: str = "none", salt: int = 0) -> dict[str, object]:
    files, info = gen_project.generate(seed, size, edit=edit, salt=salt)
    for rel, content in files.items():
        if not rel.startswith("agni/"):
            continue
        dst = out_dir / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(content if isinstance(content, bytes) else content.encode("utf-8"))
    return {
        "manifest": str((out_dir / "agni" / "app" / "agni.toml").resolve()),
        "expected_exit": int(info["expected_exit"]),
        "tree_digest": sha256_tree(out_dir / "agni"),
        "info": info,
    }


def runtime_dot_oracle(length: int) -> int:
    """Exact mathematical integer oracle for bounded byte-slice dot product."""
    total = 0
    for i in range(length):
        a = (i * 17 + 3) & 0xFF
        b = (i * 31 + 11) & 0xFF
        total += a * b
    return total
