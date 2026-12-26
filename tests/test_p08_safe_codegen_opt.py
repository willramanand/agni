"""P08 safe codegen optimizations: bounds elision, guarded fast loops, NRVO,
direct-in-place assign, immutable indirect params, checked loop induction,
kill switches, and cache isolation.

Usage:
    python -I tests/test_p08_safe_codegen_opt.py <agni_exe> [<work_dir>]
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

EXE_EXT = ".exe" if os.name == "nt" else ""

AGNI_BIN: Path | None = None
WORK_ROOT: Path | None = None
_TEMP_DIR: tempfile.TemporaryDirectory[str] | None = None

_OPT_ENV_KEYS = (
    "AGNI_DAEMON",
    "CRUX_DAEMON",
    "AGNI_INTERNAL_OPT_BOUNDS",
    "AGNI_INTERNAL_OPT_AGGREGATE",
    "AGNI_INTERNAL_OPT_INDUCTION",
    "AGNI_INTERNAL_OPT_TRACE",
    "AGNI_INTERNAL_SINK_CHECK",
    "AGNI_INTERNAL_OPT_REPORT",
    "AGNI_INTERNAL_EMIT_ASM",
    "AGNI_INTERNAL_EMIT_OPT_IR",
    "AGNI_INTERNAL_EXPLAIN_INLINING",
    "AGNI_INTERNAL_EXPLAIN_VECTORIZATION",
)


def _resolve_config() -> tuple[Path, Path]:
    global AGNI_BIN, WORK_ROOT, _TEMP_DIR
    if AGNI_BIN is not None:
        if WORK_ROOT is None:
            _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p08_safe_codegen_opt_")
            WORK_ROOT = Path(_TEMP_DIR.name).resolve()
        return AGNI_BIN, WORK_ROOT

    env_bin = os.environ.get("AGNI_BIN")
    if env_bin:
        AGNI_BIN = Path(env_bin).resolve(strict=True)
        if WORK_ROOT is None:
            _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p08_safe_codegen_opt_")
            WORK_ROOT = Path(_TEMP_DIR.name).resolve()
        return AGNI_BIN, WORK_ROOT
    raise RuntimeError(
        "Provide <agni_exe> [<work_dir>] or set AGNI_BIN environment variable"
    )


def _normalize_ir(text: str) -> str:
    text = text.replace("\r\n", "\n")
    text = re.sub(
        r'^source_filename = ".*"$',
        'source_filename = "<norm>"',
        text,
        flags=re.M,
    )
    text = re.sub(
        r'^; ModuleID = ".*"$',
        '; ModuleID = "<norm>"',
        text,
        flags=re.M,
    )
    return text


def _read_emitted_ir(cache_dir: Path) -> str:
    ir_files = sorted(cache_dir.rglob("ir/*.ll"))
    if not ir_files:
        raise AssertionError(f"No emitted LLVM IR files found under {cache_dir}")
    chunks: list[str] = []
    for path in ir_files:
        chunks.append(f"; === {path.name} ===\n")
        chunks.append(path.read_text(encoding="utf-8", errors="replace"))
    return _normalize_ir("".join(chunks))


def _extract_ir_function(ir_text: str, name_fragment: str) -> tuple[str, str]:
    escaped = re.escape(name_fragment)
    pattern = re.compile(
        rf'^(define [^\n]*(?:@|\$|\.|"){escaped}"?\s*\([^\n]*\{{.*?^\}})',
        re.M | re.S,
    )
    match = pattern.search(ir_text)
    if not match:
        raise AssertionError(
            f"Could not locate LLVM IR function matching {name_fragment!r}"
        )
    body = match.group(1)
    header = body.split("\n", 1)[0]
    return header, body


def _count_panic_calls(ir_body: str, panic_code: str | None = None) -> int:
    if panic_code is None:
        return len(re.findall(r"\bcall\b[^\n]*@agni_panic\b", ir_body))
    # Count either panic calls whose block/args mention the code or explicit code strings.
    lines = ir_body.splitlines()
    count = 0
    for idx, line in enumerate(lines):
        if "@agni_panic" not in line:
            continue
        window = "\n".join(lines[max(0, idx - 4) : idx + 1])
        if panic_code in window:
            count += 1
    return count


def _count_allocas(ir_body: str) -> int:
    return len(re.findall(r"=\s*alloca\b", ir_body))


def _count_memcpys(ir_body: str) -> int:
    return len(re.findall(r"\bcall\b[^\n]*@llvm\.memcpy\.", ir_body))


def _extract_panic_loc(stderr: str, code: str) -> str | None:
    match = re.search(rf"([^\s:]+:\d+:\d+:\s*{re.escape(code)})", stderr)
    return match.group(1) if match else None


def _has_fast_loop_without_panic(ir_body: str) -> bool:
    blocks: dict[str, str] = {}
    current_label = "entry"
    buf: list[str] = []
    for line in ir_body.splitlines()[1:]:
        if line == "}":
            break
        label_match = re.match(r"^([A-Za-z0-9_.$]+):", line)
        if label_match:
            blocks[current_label] = "\n".join(buf)
            current_label = label_match.group(1)
            buf = []
        else:
            buf.append(line)
    blocks[current_label] = "\n".join(buf)

    panic_free = {
        label for label, content in blocks.items() if "@agni_panic" not in content
    }
    all_edges: dict[str, list[str]] = {}
    edges: dict[str, list[str]] = {}
    for label, content in blocks.items():
        all_targets = [
            match.group(1)
            for match in re.finditer(r"\blabel\s+%([A-Za-z0-9_.$]+)\b", content)
        ]
        all_edges[label] = all_targets
        if label in panic_free:
            edges[label] = [t for t in all_targets if t in panic_free]

    # Tarjan SCC over panic-free blocks to detect a genuine panic-free loop cycle.
    index = 0
    indices: dict[str, int] = {}
    lowlink: dict[str, int] = {}
    stack: list[str] = []
    on_stack: set[str] = set()
    sccs: list[set[str]] = []

    def strongconnect(node: str) -> None:
        nonlocal index
        indices[node] = index
        lowlink[node] = index
        index += 1
        stack.append(node)
        on_stack.add(node)
        for nxt in edges.get(node, ()):
            if nxt not in indices:
                strongconnect(nxt)
                lowlink[node] = min(lowlink[node], lowlink[nxt])
            elif nxt in on_stack:
                lowlink[node] = min(lowlink[node], indices[nxt])
        if lowlink[node] == indices[node]:
            comp: set[str] = set()
            while True:
                member = stack.pop()
                on_stack.remove(member)
                comp.add(member)
                if member == node:
                    break
            sccs.append(comp)

    for node in panic_free:
        if node not in indices:
            strongconnect(node)

    for comp in sccs:
        is_cycle = len(comp) > 1 or any(
            node in edges.get(node, ()) for node in comp
        )
        if not is_cycle:
            continue
        if any(
            target not in panic_free
            for node in comp
            for target in all_edges.get(node, ())
        ):
            continue
        combined = "\n".join(blocks[node] for node in comp)
        if "load " in combined and "store " in combined:
            return True
    return False


def _extract_asm_function(asm_text: str, name_fragment: str) -> str:
    escaped = re.escape(name_fragment)
    label_re = re.compile(rf'^"?[^"\n]*{escaped}"?\s*:', re.M)
    match = label_re.search(asm_text)
    if not match:
        raise AssertionError(
            f"Could not locate assembly function matching {name_fragment!r}"
        )
    start = match.start()
    rest = asm_text[match.end() :]
    end_re = re.compile(
        r"^(?:\s*\.seh_endproc\b|\s*\.cfi_endproc\b|\s*\.size\b|\"?[A-Za-z_][^\s:]*\":|[A-Za-z_][A-Za-z0-9_.$]*:)",
        re.M,
    )
    end_match = end_re.search(rest)
    if end_match:
        return asm_text[start : match.end() + end_match.end()]
    return asm_text[start:]


class SafeCodegenOptTests(unittest.TestCase):
    agni: Path
    work_root: Path
    case_dir: Path
    std_cache: Path
    _seq: int = 0

    @classmethod
    def setUpClass(cls) -> None:
        cls.agni, cls.work_root = _resolve_config()

    def setUp(self) -> None:
        self.case_dir = self.work_root / self._testMethodName
        if self.case_dir.exists():
            shutil.rmtree(self.case_dir)
        self.case_dir.mkdir(parents=True)
        self.std_cache = self.case_dir / "std-cache"
        self.std_cache.mkdir()
        self._seq = 0

    def _make_env(self, extra: dict[str, str] | None = None) -> dict[str, str]:
        env = os.environ.copy()
        for key in _OPT_ENV_KEYS:
            env.pop(key, None)
        env["AGNI_DAEMON"] = "off"
        env["AGNI_STD_CACHE"] = str(self.std_cache)
        if extra:
            env.update(extra)
        return env

    def _build_and_run(
        self,
        src: Path,
        tag: str,
        *,
        cache_dir: Path | None = None,
        opt_level: int = 2,
        emit_llvm: bool = False,
        format_json: bool = False,
        sink_check: bool = False,
        extra_args: list[str] | None = None,
        extra_env: dict[str, str] | None = None,
    ) -> tuple[subprocess.CompletedProcess[str], subprocess.CompletedProcess[str], Path]:
        self._seq += 1
        if cache_dir is None:
            cache_dir = self.case_dir / f"cache_{self._seq:02d}_{tag}"
        out_exe = self.case_dir / f"{self._seq:02d}_{tag}{EXE_EXT}"
        cmd = [
            str(self.agni),
            "build",
            str(src),
            "-o",
            str(out_exe),
            "--cache-root",
            str(cache_dir),
            "--no-daemon",
            "--debug=none",
            f"--opt-level={opt_level}",
        ]
        if emit_llvm:
            cmd.append("--emit-llvm")
        if format_json:
            cmd.extend(["--format", "json"])
        if extra_args:
            cmd.extend(extra_args)

        env_overrides: dict[str, str] = {}
        if sink_check:
            env_overrides["AGNI_INTERNAL_SINK_CHECK"] = "1"
        if extra_env:
            env_overrides.update(extra_env)

        build_proc = subprocess.run(
            cmd,
            cwd=str(src.parent),
            env=self._make_env(env_overrides),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=180,
            check=False,
        )
        self.assertEqual(
            build_proc.returncode,
            0,
            f"{tag} build failed:\nCMD: {' '.join(cmd)}\nSTDOUT:\n{build_proc.stdout}\nSTDERR:\n{build_proc.stderr}",
        )
        run_proc = subprocess.run(
            [str(out_exe)],
            cwd=str(src.parent),
            env=self._make_env(),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=30,
            check=False,
        )
        return build_proc, run_proc, cache_dir

    def _write_src(self, filename: str, content: str) -> Path:
        path = self.case_dir / filename
        path.write_text(content, encoding="utf-8")
        return path

    def test_01_bounds_elision_guarded_loop_and_vectorization(self) -> None:
        src = self._write_src(
            "bounds_pos.agni",
            """module main;
import std::io;

@codegen::noinline
fn sum_slice(a: Slice<i32>): i32 {
    var sum: i32 = 0;
    for (var i: usize = 0; i < a.len(); i += 1) {
        sum = sum +% a[i];
    }
    return sum;
}

@codegen::noinline
fn add_slices(dst: SliceMut<i32>, a: Slice<i32>, b: Slice<i32>) {
    for (var i: usize = 0; i < a.len(); i += 1) {
        dst[i] = a[i] +% b[i];
    }
}

@codegen::noinline
fn run_case(a: Slice<i32>, b: Slice<i32>, dst: SliceMut<i32>, n: usize): i32 {
    add_slices(dst, a, b);
    let s1 = sum_slice(a);
    let s2 = sum_slice(&*dst);
    return ((n as i32) *% 17) +% s1 +% s2;
}

fn main(): i32 {
    var a: i32[64] = [0; 64];
    var b: i32[64] = [0; 64];
    var dst: i32[64] = [0; 64];
    for (var i: usize = 0; i < 64; i += 1) {
        a[i] = (i as i32) *% 3 +% 1;
        b[i] = (i as i32) *% 5 -% 2;
    }
    let sizes: usize[12] = [0, 1, 3, 4, 5, 7, 8, 9, 15, 16, 17, 64];
    var acc: i32 = 0;
    for (var k: usize = 0; k < sizes.len(); k += 1) {
        let n = sizes[k];
        acc = acc +% run_case(a[0..n], b[0..n], &mut dst[0..n], n);
    }
    // Unaligned subslice &a[1..18] (length 17 starting at offset 1).
    acc = acc +% run_case(&a[1..18], &b[1..18], &mut dst[1..18], 17);
    discard io::println($"{acc}");
    return 0;
}
""",
        )

        _, o0_run, _ = self._build_and_run(src, "o0_oracle", opt_level=0)
        self.assertEqual(o0_run.returncode, 0, o0_run.stderr)

        _, on_run, on_cache = self._build_and_run(
            src,
            "bounds_on_ir",
            opt_level=2,
            emit_llvm=True,
            sink_check=True,
            extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "on"},
        )
        self.assertEqual(on_run.returncode, 0, on_run.stderr)
        self.assertEqual(on_run.stdout, o0_run.stdout)

        _, off_run, off_cache = self._build_and_run(
            src,
            "bounds_off_ir",
            opt_level=2,
            emit_llvm=True,
            extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "off"},
        )
        self.assertEqual(off_run.returncode, 0, off_run.stderr)
        self.assertEqual(off_run.stdout, o0_run.stdout)

        on_ir = _read_emitted_ir(on_cache)
        off_ir = _read_emitted_ir(off_cache)

        _, on_sum_body = _extract_ir_function(on_ir, "sum_slice")
        _, off_sum_body = _extract_ir_function(off_ir, "sum_slice")
        on_sum_panics = _count_panic_calls(on_sum_body)
        off_sum_panics = _count_panic_calls(off_sum_body)
        self.assertLess(
            on_sum_panics,
            off_sum_panics,
            f"expected fewer agni_panic calls in sum_slice with OPT_BOUNDS=on "
            f"({on_sum_panics} vs {off_sum_panics})",
        )

        _, on_add_body = _extract_ir_function(on_ir, "add_slices")
        _, off_add_body = _extract_ir_function(off_ir, "add_slices")
        self.assertTrue(
            _has_fast_loop_without_panic(on_add_body),
            f"expected panic-free guarded fast loop in add_slices with OPT_BOUNDS=on:\n{on_add_body}",
        )
        self.assertGreater(
            _count_panic_calls(off_add_body),
            0,
            "expected bounds-check agni_panic calls in add_slices with OPT_BOUNDS=off",
        )

        # Verify real vectorization evidence via --optimization-report and --emit-asm.
        opt_report = self.case_dir / "vec_report.json"
        opt_asm = self.case_dir / "vec_out.s"
        _, report_run, _ = self._build_and_run(
            src,
            "bounds_on_vec",
            opt_level=2,
            format_json=True,
            extra_args=[
                f"--optimization-report={opt_report}",
                "--explain-vectorization",
                f"--emit-asm={opt_asm}",
            ],
            extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "on"},
        )
        self.assertEqual(report_run.returncode, 0, report_run.stderr)
        self.assertEqual(report_run.stdout, o0_run.stdout)

        report_data = json.loads(opt_report.read_text(encoding="utf-8"))
        remarks = report_data.get("llvm_remarks", [])
        vec_remarks = [
            r
            for r in remarks
            if "vector" in json.dumps(r).lower()
            and "add_slices" in json.dumps(r).lower()
        ]
        asm_text = opt_asm.read_text(encoding="utf-8", errors="replace")
        add_slices_asm = _extract_asm_function(asm_text, "add_slices")
        has_vec_asm = bool(
            re.search(r"\b(vpaddd|paddd)\b", add_slices_asm)
            and re.search(r"%?(xmm|ymm|zmm)\d+", add_slices_asm)
        )
        self.assertTrue(
            bool(vec_remarks) or has_vec_asm,
            f"expected vectorization remark or SIMD add asm in add_slices.\n"
            f"vec_remarks={vec_remarks}\nadd_slices_asm=\n{add_slices_asm[:1600]}",
        )

    def test_02_adversarial_short_secondary_slice_and_mutated_index(self) -> None:
        short_src = self._write_src(
            "short_secondary.agni",
            """module main;
import std::io;

@codegen::noinline
fn add_short_pure(dst: SliceMut<i32>, a: Slice<i32>, b: Slice<i32>) {
    for (var i: usize = 0; i < a.len(); i += 1) {
        dst[i] = a[i] +% b[i];
    }
}

@codegen::noinline
fn add_short_traced(dst: SliceMut<i32>, a: Slice<i32>, b: Slice<i32>) {
    for (var i: usize = 0; i < a.len(); i += 1) {
        dst[i] = a[i] +% b[i];
        discard io::eprint($"{i}:{dst[i]}\\n");
    }
}

fn main(): i32 {
    var a: i32[10] = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10];
    var b: i32[3] = [100, 200, 300];
    var dst: i32[10] = [0; 10];
    add_short_traced(&mut dst[..], &a[..], &b[..]);
    add_short_pure(&mut dst[..], &a[..], &b[..]);
    return 0;
}
""",
        )

        _, on_traced, _ = self._build_and_run(
            short_src,
            "short_traced_on",
            opt_level=2,
            sink_check=True,
            extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "on"},
        )
        _, off_traced, _ = self._build_and_run(
            short_src,
            "short_traced_off",
            opt_level=2,
            extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "off"},
        )
        self.assertNotEqual(on_traced.returncode, 0, "short secondary slice must panic")
        self.assertNotEqual(off_traced.returncode, 0, "baseline short slice must panic")
        self.assertIn("0:101\n1:202\n2:303\n", on_traced.stderr)
        self.assertIn("0:101\n1:202\n2:303\n", off_traced.stderr)
        self.assertEqual(
            _extract_panic_loc(on_traced.stderr, "P0006"),
            _extract_panic_loc(off_traced.stderr, "P0006"),
            f"panic location mismatch:\nON:\n{on_traced.stderr}\nOFF:\n{off_traced.stderr}",
        )
        self.assertIsNotNone(_extract_panic_loc(on_traced.stderr, "P0006"))

        # Pure no-call loop hitting the guarded slow fallback path directly.
        pure_src = self._write_src(
            "short_pure.agni",
            """module main;

@codegen::noinline
fn add_short_pure(dst: SliceMut<i32>, a: Slice<i32>, b: Slice<i32>) {
    for (var i: usize = 0; i < a.len(); i += 1) {
        dst[i] = a[i] +% b[i];
    }
}

fn main(): i32 {
    var a: i32[10] = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10];
    var b: i32[3] = [100, 200, 300];
    var dst: i32[10] = [0; 10];
    add_short_pure(&mut dst[..], &a[..], &b[..]);
    return 0;
}
""",
        )
        _, on_pure, _ = self._build_and_run(
            pure_src,
            "short_pure_on",
            opt_level=2,
            extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "on"},
        )
        _, off_pure, _ = self._build_and_run(
            pure_src,
            "short_pure_off",
            opt_level=2,
            extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "off"},
        )
        self.assertNotEqual(on_pure.returncode, 0, "pure short secondary slice must panic")
        self.assertEqual(
            _extract_panic_loc(on_pure.stderr, "P0006"),
            _extract_panic_loc(off_pure.stderr, "P0006"),
        )
        self.assertIsNotNone(_extract_panic_loc(on_pure.stderr, "P0006"))

        # Mutated loop index inside body must retain bounds check and panic cleanly.
        mut_idx_src = self._write_src(
            "mutated_index.agni",
            """module main;

@codegen::noinline
fn mutated_sum(a: Slice<i32>): i32 {
    var sum: i32 = 0;
    for (var i: usize = 0; i < a.len(); i += 1) {
        i += 2;
        sum = sum +% a[i];
    }
    return sum;
}

fn main(): i32 {
    let a: i32[5] = [1, 2, 3, 4, 5];
    return mutated_sum(&a[..]);
}
""",
        )
        _, on_mut, _ = self._build_and_run(
            mut_idx_src,
            "mut_idx_on",
            opt_level=2,
            extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "on"},
        )
        _, off_mut, _ = self._build_and_run(
            mut_idx_src,
            "mut_idx_off",
            opt_level=2,
            extra_env={"AGNI_INTERNAL_OPT_BOUNDS": "off"},
        )
        self.assertNotEqual(on_mut.returncode, 0, "mutated index OOB must panic")
        self.assertEqual(
            _extract_panic_loc(on_mut.stderr, "P0006"),
            _extract_panic_loc(off_mut.stderr, "P0006"),
        )
        self.assertIsNotNone(_extract_panic_loc(on_mut.stderr, "P0006"))

    def test_03_nrvo_direct_assign_and_immutable_indirect_params(self) -> None:
        table_vals = ", ".join(str(k) for k in range(64))
        src = self._write_src(
            "aggregate_pos.agni",
            f"""module main;
import std::io;

struct State {{
    x: u32;
    count: u64;
    a: u64;
    b: u64;
}}

@codegen::noinline
fn step_state(s: State): State {{
    var t: State = s;
    t.x ^= t.x << 13;
    t.x ^= t.x >> 17;
    t.x ^= t.x << 5;
    t.count += 1;
    return t;
}}

@codegen::noinline
fn make_state(x: u32): State {{
    return State {{ x: x, count: 1, a: 2, b: 3 }};
}}

@codegen::noinline
fn lookup_step(table: u8[64], x: u32): u32 {{
    var y: u32 = x;
    y ^= y << 13;
    y ^= y >> 17;
    y ^= y << 5;
    return y ^ (table[(x & 63) as usize] as u32);
}}

@codegen::noinline
fn array_param_kernel(n: u32): u32 {{
    let table: u8[64] = [{table_vals}];
    var x: u32 = 0x12345678;
    for (var i: u32 = 0; i < n; i += 1) {{
        x = lookup_step(table, x);
    }}
    return x;
}}

@codegen::noinline
fn assign_kernel(n: u32): u32 {{
    var s: State = State {{ x: 0x12345678, count: 0, a: 1, b: 2 }};
    for (var i: u32 = 0; i < n; i += 1) {{
        let next_x: u32 = s.x +% i +% 1;
        s = make_state(next_x);
    }}
    return s.x;
}}

@codegen::noinline
fn step_kernel(n: u32): u32 {{
    var s: State = State {{ x: 0x12345678, count: 0, a: 1, b: 2 }};
    for (var i: u32 = 0; i < n; i += 1) {{
        s = step_state(s);
    }}
    return s.x +% (s.count as u32);
}}

fn main(): i32 {{
    let r1 = step_kernel(32);
    let r2 = array_param_kernel(32);
    let r3 = assign_kernel(32);
    discard io::println($"{{r1}} {{r2}} {{r3}}");
    return 0;
}}
""",
        )

        _, o0_run, _ = self._build_and_run(src, "agg_o0", opt_level=0)
        self.assertEqual(o0_run.returncode, 0, o0_run.stderr)

        _, on_run, on_cache = self._build_and_run(
            src,
            "agg_on",
            opt_level=2,
            emit_llvm=True,
            sink_check=True,
            extra_env={"AGNI_INTERNAL_OPT_AGGREGATE": "on"},
        )
        self.assertEqual(on_run.returncode, 0, on_run.stderr)
        self.assertEqual(on_run.stdout, o0_run.stdout)

        _, off_run, off_cache = self._build_and_run(
            src,
            "agg_off",
            opt_level=2,
            emit_llvm=True,
            extra_env={"AGNI_INTERNAL_OPT_AGGREGATE": "off"},
        )
        self.assertEqual(off_run.returncode, 0, off_run.stderr)
        self.assertEqual(off_run.stdout, o0_run.stdout)

        on_ir = _read_emitted_ir(on_cache)
        off_ir = _read_emitted_ir(off_cache)

        on_step_hdr, on_step_body = _extract_ir_function(on_ir, "step_state")
        _, off_step_body = _extract_ir_function(off_ir, "step_state")
        self.assertIn("sret(", on_step_hdr)
        self.assertLess(
            _count_allocas(on_step_body),
            _count_allocas(off_step_body),
            f"expected NRVO to eliminate %t stack alloca in step "
            f"({_count_allocas(on_step_body)} vs {_count_allocas(off_step_body)})",
        )

        on_lookup_hdr, _ = _extract_ir_function(on_ir, "lookup_step")
        for attr in ("noalias", "readonly", "captures(none)"):
            self.assertIn(
                attr,
                on_lookup_hdr,
                f"expected {attr!r} on immutable indirect param of lookup_step: {on_lookup_hdr}",
            )

        _, on_arr_body = _extract_ir_function(on_ir, "array_param_kernel")
        _, off_arr_body = _extract_ir_function(off_ir, "array_param_kernel")
        self.assertLess(
            _count_allocas(on_arr_body) + _count_memcpys(on_arr_body),
            _count_allocas(off_arr_body) + _count_memcpys(off_arr_body),
            f"expected zero-copy immutable indirect arg to cut allocas/memcpys in array_param_kernel:\n"
            f"ON: allocas={_count_allocas(on_arr_body)} memcpys={_count_memcpys(on_arr_body)}\n"
            f"OFF: allocas={_count_allocas(off_arr_body)} memcpys={_count_memcpys(off_arr_body)}",
        )

        _, on_assign_body = _extract_ir_function(on_ir, "assign_kernel")
        _, off_assign_body = _extract_ir_function(off_ir, "assign_kernel")
        self.assertLess(
            _count_allocas(on_assign_body) + _count_memcpys(on_assign_body),
            _count_allocas(off_assign_body) + _count_memcpys(off_assign_body),
            f"expected direct-in-place assign to cut allocas/memcpys in assign_kernel:\n"
            f"ON: allocas={_count_allocas(on_assign_body)} memcpys={_count_memcpys(on_assign_body)}\n"
            f"OFF: allocas={_count_allocas(off_assign_body)} memcpys={_count_memcpys(off_assign_body)}",
        )

    def test_04_adversarial_aliasing_early_return_and_float_specials(self) -> None:
        src = self._write_src(
            "aggregate_neg.agni",
            """module main;
import std::io;
import std::memory;

struct Pair {
    a: u64;
    b: u64;
    c: u64;
    d: u64;
}

struct State {
    x: u32;
    count: u64;
    a: u64;
    b: u64;
}

@codegen::noinline
fn step_early(s: State, flag: bool): State {
    var t: State = s;
    t.x ^= t.x << 13;
    if (flag) {
        return State { x: 99, count: 7, a: 3, b: 4 };
    }
    t.count += 1;
    return t;
}

@codegen::noinline
fn swap_pair(): u64 {
    var p: Pair = Pair { a: 11, b: 22, c: 33, d: 44 };
    p = Pair { a: p.b, b: p.a, c: p.d, d: p.c };
    return p.a *% 1000000 +% p.b *% 10000 +% p.c *% 100 +% p.d;
}

@codegen::noinline
fn float_specials(): u64 {
    let f32_vals: f32[5] = [0.0 / 0.0, 0.0, -0.0, 1.0 / 0.0, -1.0 / 0.0];
    let f64_vals: f64[5] = [0.0 / 0.0, 0.0, -0.0, 1.0 / 0.0, -1.0 / 0.0];
    var h: u64 = 0;
    let nz32: f32 = -0.0;
    let nz64: f64 = -0.0;
    for (var i: usize = 0; i < f32_vals.len(); i += 1) {
        let v32 = f32_vals[i] + nz32;
        let b32 = memory::bitcast<u32>(v32) as u64;
        h = (h *% 1315423911) ^ b32;
    }
    for (var j: usize = 0; j < f64_vals.len(); j += 1) {
        let v64 = f64_vals[j] + nz64;
        let b64 = memory::bitcast<u64>(v64);
        h = (h *% 1315423911) ^ b64;
    }
    return h;
}

fn main(): i32 {
    let s0 = State { x: 0x12345678, count: 0, a: 1, b: 2 };
    let e_true = step_early(s0, true);
    let e_false = step_early(s0, false);
    let sw = swap_pair();
    let fl = float_specials();
    discard io::println($"{e_true.x} {e_true.count} {e_false.x} {e_false.count} {sw} {fl}");
    return 0;
}
""",
        )

        _, o0_run, _ = self._build_and_run(src, "neg_o0", opt_level=0)
        self.assertEqual(o0_run.returncode, 0, o0_run.stderr)

        _, on_run, on_cache = self._build_and_run(
            src,
            "neg_on",
            opt_level=2,
            emit_llvm=True,
            sink_check=True,
            extra_env={
                "AGNI_INTERNAL_OPT_BOUNDS": "on",
                "AGNI_INTERNAL_OPT_AGGREGATE": "on",
            },
        )
        self.assertEqual(on_run.returncode, 0, on_run.stderr)
        self.assertEqual(on_run.stdout, o0_run.stdout)

        _, off_run, off_cache = self._build_and_run(
            src,
            "neg_off",
            opt_level=2,
            emit_llvm=True,
            extra_env={
                "AGNI_INTERNAL_OPT_BOUNDS": "off",
                "AGNI_INTERNAL_OPT_AGGREGATE": "off",
            },
        )
        self.assertEqual(off_run.returncode, 0, off_run.stderr)
        self.assertEqual(off_run.stdout, o0_run.stdout)

        # Ensure swap_pair produced exact non-clobbered values.
        self.assertIn(" 22114433 ", on_run.stdout)

        # Ensure unsound NRVO did NOT fire on step_early (early return of different State).
        on_ir = _read_emitted_ir(on_cache)
        off_ir = _read_emitted_ir(off_cache)
        _, on_early = _extract_ir_function(on_ir, "step_early")
        _, off_early = _extract_ir_function(off_ir, "step_early")
        self.assertEqual(
            _count_allocas(on_early),
            _count_allocas(off_early),
            f"step_early must NOT apply NRVO ({_count_allocas(on_early)} vs {_count_allocas(off_early)})",
        )

    def test_05_checked_loop_induction_positive_and_negative(self) -> None:
        pos_src = self._write_src(
            "ind_pos.agni",
            """module main;
import std::io;

@codegen::noinline
fn sum_u32(n: u32): u32 {
    var acc: u32 = 0;
    for (var i: u32 = 0; i < n; i += 1) {
        acc = acc +% i;
    }
    return acc;
}

fn main(): i32 {
    discard io::println($"{sum_u32(100)}");
    return 0;
}
""",
        )

        _, o0_run, _ = self._build_and_run(pos_src, "ind_o0", opt_level=0)
        _, on_run, on_cache = self._build_and_run(
            pos_src,
            "ind_on",
            opt_level=2,
            emit_llvm=True,
            sink_check=True,
            extra_env={"AGNI_INTERNAL_OPT_INDUCTION": "on"},
        )
        _, off_run, off_cache = self._build_and_run(
            pos_src,
            "ind_off",
            opt_level=2,
            emit_llvm=True,
            extra_env={"AGNI_INTERNAL_OPT_INDUCTION": "off"},
        )
        self.assertEqual(on_run.returncode, 0, on_run.stderr)
        self.assertEqual(on_run.stdout, o0_run.stdout)
        self.assertEqual(off_run.stdout, o0_run.stdout)

        on_ir = _read_emitted_ir(on_cache)
        off_ir = _read_emitted_ir(off_cache)
        _, on_body = _extract_ir_function(on_ir, "sum_u32")
        _, off_body = _extract_ir_function(off_ir, "sum_u32")
        self.assertLess(
            _count_panic_calls(on_body),
            _count_panic_calls(off_body),
            f"expected fewer P0001 agni_panic calls in sum_u32 with OPT_INDUCTION=on "
            f"({_count_panic_calls(on_body)} vs {_count_panic_calls(off_body)})",
        )

        # Negative test: `<= 255` on u8 MUST still panic with P0001.
        neg_src = self._write_src(
            "ind_neg_le.agni",
            """module main;

@codegen::noinline
fn loop_u8_le(): u32 {
    var acc: u32 = 0;
    for (var i: u8 = 0; i <= 255; i += 1) {
        acc = acc +% (i as u32);
    }
    return acc;
}

fn main(): i32 {
    return loop_u8_le() as i32;
}
""",
        )
        _, neg_on, _ = self._build_and_run(
            neg_src,
            "ind_neg_on",
            opt_level=2,
            extra_env={"AGNI_INTERNAL_OPT_INDUCTION": "on"},
        )
        _, neg_off, _ = self._build_and_run(
            neg_src,
            "ind_neg_off",
            opt_level=2,
            extra_env={"AGNI_INTERNAL_OPT_INDUCTION": "off"},
        )
        self.assertNotEqual(neg_on.returncode, 0, "u8 <= 255 loop must overflow panic")
        self.assertNotEqual(neg_off.returncode, 0, "baseline u8 <= 255 loop must panic")
        self.assertEqual(
            _extract_panic_loc(neg_on.stderr, "P0001"),
            _extract_panic_loc(neg_off.stderr, "P0001"),
        )
        self.assertIsNotNone(_extract_panic_loc(neg_on.stderr, "P0001"))

    def test_06_kill_switches_and_cache_isolation(self) -> None:
        src = self._write_src(
            "cache_iso.agni",
            """module main;

struct State {
    x: u32;
    count: u64;
    a: u64;
    b: u64;
}

@codegen::noinline
fn sum_slice(a: Slice<i32>): i32 {
    var sum: i32 = 0;
    for (var i: usize = 0; i < a.len(); i += 1) {
        sum = sum +% a[i];
    }
    return sum;
}

@codegen::noinline
fn step(s: State): State {
    var t: State = s;
    t.x ^= t.x << 13;
    t.count += 1;
    return t;
}

@codegen::noinline
fn sum_u32(n: u32): u32 {
    var acc: u32 = 0;
    for (var i: u32 = 0; i < n; i += 1) {
        acc = acc +% i;
    }
    return acc;
}

fn main(): i32 {
    let a: i32[8] = [1, 2, 3, 4, 5, 6, 7, 8];
    let s = step(State { x: 7, count: 0, a: 1, b: 2 });
    return (sum_slice(&a[..]) +% (s.x as i32) +% (sum_u32(10) as i32)) & 0x7f;
}
""",
        )
        switch_specs = (
            ("AGNI_INTERNAL_OPT_BOUNDS", "sum_slice", ("step", "sum_u32")),
            ("AGNI_INTERNAL_OPT_AGGREGATE", "step", ("sum_slice", "sum_u32")),
            ("AGNI_INTERNAL_OPT_INDUCTION", "sum_u32", ("step",)),
        )
        all_switches = tuple(spec[0] for spec in switch_specs)
        for switch, target_fn, unchanged_fns in switch_specs:
            with self.subTest(switch=switch):
                shared_cache = self.case_dir / f"shared_{switch.lower()}"
                env_on = {k: "off" for k in all_switches}
                env_on[switch] = "on"
                env_off = {k: "off" for k in all_switches}

                _, on_run, _ = self._build_and_run(
                    src,
                    f"{switch}_on",
                    cache_dir=shared_cache,
                    opt_level=2,
                    emit_llvm=True,
                    extra_env=env_on,
                )
                ir_on = _read_emitted_ir(shared_cache)

                # Clear only emitted .ll snapshots (keep object/manifest cache intact)
                # so ir_off reflects strictly the second build and catches stale cache hits.
                for ll_file in list(shared_cache.rglob("ir/*.ll")):
                    ll_file.unlink()

                _, off_run, _ = self._build_and_run(
                    src,
                    f"{switch}_off",
                    cache_dir=shared_cache,
                    opt_level=2,
                    emit_llvm=True,
                    extra_env=env_off,
                )
                ir_off = _read_emitted_ir(shared_cache)

                self.assertEqual(on_run.returncode, off_run.returncode)
                _, on_target = _extract_ir_function(ir_on, target_fn)
                _, off_target = _extract_ir_function(ir_off, target_fn)
                self.assertNotEqual(
                    on_target,
                    off_target,
                    f"expected {switch} to change {target_fn} IR (or stale cache hit)",
                )
                for other_fn in unchanged_fns:
                    _, on_other = _extract_ir_function(ir_on, other_fn)
                    _, off_other = _extract_ir_function(ir_off, other_fn)
                    self.assertEqual(
                        on_other,
                        off_other,
                        f"toggling {switch} unexpectedly changed unrelated function {other_fn}",
                    )


def main() -> int:
    global AGNI_BIN, WORK_ROOT
    args = sys.argv[1:]
    if args and not args[0].startswith("-"):
        AGNI_BIN = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-"):
        WORK_ROOT = Path(args.pop(0)).resolve()
        WORK_ROOT.mkdir(parents=True, exist_ok=True)
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(SafeCodegenOptTests)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    raise SystemExit(main())
