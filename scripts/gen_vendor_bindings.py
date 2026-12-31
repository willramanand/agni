"""Generate or verify committed std vendored-C binding leaves via `agni bind-c --cimport`.

Usage:
  python -I scripts/gen_vendor_bindings.py <lib>|--all --built-root DIR [--agni PATH] [--cimport-cache DIR] [--target PROFILE|TRIPLE] [--sysroot DIR] [--check]
  python -I scripts/gen_vendor_bindings.py <lib> --built DIR [--agni PATH] [--cimport-cache DIR] [--out PATH] [--target PROFILE|TRIPLE] [--sysroot DIR] [--check]
"""
import difflib
import os
import re
import subprocess
import sys
import tomllib
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
VENDOR = REPO / "third_party" / "vendor"
BIND_SYS = VENDOR / "_bind_sys"
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402


def find_agni(explicit=None):
    if explicit:
        return explicit
    ext = ".exe" if os.name == "nt" else ""
    for candidate in (
        REPO / "build-release" / f"agni{ext}",
        REPO / "build" / f"agni{ext}",
        REPO / "build" / "Release" / f"agni{ext}",
        REPO / "build" / "Fast" / f"agni{ext}",
    ):
        if candidate.is_file():
            return str(candidate)
    raise SystemExit("gen_vendor_bindings: agni binary not found; pass --agni PATH")


def write_if_changed(path, text):
    if path.is_file() and path.read_text(encoding="utf-8") == text:
        return False
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8", newline="\n")
    return True


def parse_blocks(text):
    """Split raw `agni bind-c --cimport` output after `module ...;` into (kind, name, text) blocks."""
    lines = text.splitlines()
    blocks = []
    i = 0
    while i < len(lines) and not lines[i].startswith("module "):
        i += 1
    i += 1  # skip `module ...;`

    def flush(buf):
        block = "\n".join(buf).strip()
        if not block or block.startswith("import "):
            return
        # Identify declaration kind + Agni name from the declaration line(s).
        for line in buf:
            m = re.match(r"^pub extern (?:\"[^\"]+\"|[A-Za-z0-9_]+) fn ([A-Za-z_][A-Za-z0-9_]*)\b", line)
            if m:
                blocks.append(("function", m.group(1), block))
                return
            m = re.match(r"^pub c (?:struct|union|enum|opaque) ([A-Za-z_][A-Za-z0-9_]*)\b", line)
            if m:
                blocks.append(("type", m.group(1), block))
                return
            m = re.match(r"^pub type ([A-Za-z_][A-Za-z0-9_]*)\b", line)
            if m:
                blocks.append(("type", m.group(1), block))
                return
            m = re.match(r"^pub const ([A-Za-z_][A-Za-z0-9_]*)\s*:", line)
            if m:
                blocks.append(("constant", m.group(1), block))
                return

    buf = []
    depth = 0
    while i < len(lines):
        line = lines[i]
        i += 1
        if not line.strip() and depth == 0:
            flush(buf)
            buf = []
            continue
        # Skip trailing `// Not bound:` skip summary footer in cached `.agni` files.
        if depth == 0 and not buf and line.startswith("// Not bound:"):
            break
        # Consecutive `pub const ...;` declarations are separated without blank lines; split each.
        if depth == 0 and buf and buf[-1].startswith("pub const ") and line.startswith("pub const "):
            flush(buf)
            buf = []
        buf.append(line)
        depth += line.count("{") - line.count("}")
    flush(buf)
    return blocks


KIND_DOC = {"function": "C function", "type": "C type", "constant": "C constant"}
FIELD_RE = re.compile(r"^(\s+)pub ([A-Za-z_][A-Za-z0-9_]*)\s*:")
def base_plain_layout(long_bytes):
    return {
        "c_char": (1, 1), "c_schar": (1, 1), "c_uchar": (1, 1),
        "i8": (1, 1), "u8": (1, 1),
        "c_short": (2, 2), "c_ushort": (2, 2), "i16": (2, 2), "u16": (2, 2),
        "c_int": (4, 4), "c_uint": (4, 4), "i32": (4, 4), "u32": (4, 4), "f32": (4, 4),
        "c_long": (long_bytes, long_bytes), "c_ulong": (long_bytes, long_bytes),
        "c_longlong": (8, 8), "c_ulonglong": (8, 8),
        "c_size": (8, 8), "c_ptrdiff": (8, 8), "i64": (8, 8), "u64": (8, 8),
        "isize": (8, 8), "usize": (8, 8), "f64": (8, 8),
        "i128": (16, 16), "u128": (16, 16),
    }


def compute_plain_types_for_abi(items, long_bytes):
    """Determine which allow-listed C types satisfy `Plain` under one `c_long` ABI width."""
    layouts = base_plain_layout(long_bytes)
    typedefs = []
    structs = []
    for kind, item_name, block in items:
        if kind != "type":
            continue
        em = re.search(r"^pub c enum [A-Za-z_][A-Za-z0-9_]*\s*:\s*([A-Za-z0-9_]+)\s*\{", block, re.M)
        if em:
            base = em.group(1)
            if base in layouts:
                layouts[item_name] = layouts[base]
            continue
        tm = re.search(r"^pub type [A-Za-z_][A-Za-z0-9_]*\s*=\s*([^;]+);", block, re.M)
        if tm:
            typedefs.append((item_name, tm.group(1).strip()))
            continue
        sm = re.search(r"^pub c struct ([A-Za-z_][A-Za-z0-9_]*)\b", block, re.M)
        if sm and "@layout::" not in block:
            fields = [
                line.split(":", 1)[1].rstrip(";").strip()
                for line in block.splitlines()
                if FIELD_RE.match(line)
            ]
            structs.append((item_name, fields))

    def type_layout(ty_expr):
        t = ty_expr.strip()
        if "*" in t or "?" in t or "fn(" in t or "fn (" in t:
            return None
        dims = []
        while t.endswith("]"):
            idx = t.rfind("[")
            if idx < 0:
                return None
            dim_str = t[idx + 1 : -1].strip()
            if not dim_str.isdigit():
                return None
            dims.append(int(dim_str))
            t = t[:idx].strip()
        base = layouts.get(t)
        if not base:
            return None
        size, align = base
        for count in dims:
            size *= count
        return (size, align)

    def struct_layout(fields):
        if not fields:
            return None
        offset = 0
        max_align = 1
        for f in fields:
            fl = type_layout(f)
            if not fl:
                return None
            f_size, f_align = fl
            if offset % f_align != 0:
                return None  # internal padding byte -> not Plain
            offset += f_size
            if f_align > max_align:
                max_align = f_align
        if offset % max_align != 0:
            return None  # trailing padding byte -> not Plain
        return (offset, max_align)

    changed = True
    while changed:
        changed = False
        for tname, rhs in typedefs:
            if tname not in layouts:
                tl = type_layout(rhs)
                if tl:
                    layouts[tname] = tl
                    changed = True
        for sname, fields in structs:
            if sname not in layouts:
                sl = struct_layout(fields)
                if sl:
                    layouts[sname] = sl
                    changed = True
    return set(layouts.keys())


def compute_plain_types(items):
    """Require `Plain` (no pointers/bools, zero padding) on BOTH LP64 and LLP64 ABIs."""
    return compute_plain_types_for_abi(items, 8) & compute_plain_types_for_abi(items, 4)


def add_link_library(block, lib_name):
    """Attach `@link::library("<lib_name>")` and `@link::vendor` above `pub extern`."""
    lines = block.splitlines()
    for idx, line in enumerate(lines):
        if line.startswith("pub extern "):
            lines.insert(idx, f'@link::library("{lib_name}")')
            lines.insert(idx + 1, "@link::vendor")
            return "\n".join(lines)
    return f'@link::library("{lib_name}")\n@link::vendor\n' + block


def add_capabilities(item_name, block, plain_types):
    """Attach LC3/LC6 capabilities (`: Copy[, Plain]`) to `c struct`/`union` and standalone `impl` to `c enum`."""
    cap = ": Copy, Plain" if item_name in plain_types else ": Copy"
    lines = block.splitlines()
    for idx, line in enumerate(lines):
        if re.match(r"^pub c (?:struct|union) [A-Za-z_][A-Za-z0-9_]*\s*\{", line):
            lines[idx] = re.sub(r"\s*\{$", f"{cap} {{", line)
            return "\n".join(lines)
        m = re.match(r"^pub c enum ([A-Za-z_][A-Za-z0-9_]*)\s*:", line)
        if m:
            lines.append(f"{m.group(1)} impl Copy, Plain;")
            return "\n".join(lines)
    return block


def add_docs(kind, item_name, block):
    """Give a generated block the `///` lines std's doc check requires (W0700 is an error in std):
    one above the item (above its attributes) and one above each `pub` field without its own."""
    out = [] if block.startswith("///") else [f"/// Binding of the {KIND_DOC[kind]} `{item_name}`."]
    prev = ""
    for line in block.splitlines():
        m = FIELD_RE.match(line)
        if m and not prev.strip().startswith("///"):
            out.append(f"{m.group(1)}/// C field `{m.group(2)}`.")
        out.append(line)
        prev = line
    return "\n".join(out)


def snapshot_cache_entries(cache_dir, target_profile):
    prefix = f"{target_profile}-"
    out = {}
    for p in cache_dir.glob(f"{prefix}*.manifest.toml"):
        out[p] = p.stat().st_mtime_ns
    return out


def find_cached_cimport_output(cache_dir, target_profile, module_name, stdout_text, before_snaps):
    """Locate the exact `<target>-<req_hash>.agni` for this invocation and prune stale cache pairs."""
    m = re.search(r"bind-c:\s+(.+?\.agni)\s+is up to date", stdout_text)
    if m:
        hit = cache_dir / m.group(1)
        if hit.is_file():
            return hit

    prefix = f"{target_profile}-"
    chosen_man = None
    for man_path in cache_dir.glob(f"{prefix}*.manifest.toml"):
        data = tomllib.loads(man_path.read_text(encoding="utf-8"))
        if data.get("target") != target_profile or data.get("module") != module_name:
            continue
        source = man_path.with_suffix("").with_suffix(".agni")
        if not source.is_file():
            continue
        if man_path not in before_snaps or man_path.stat().st_mtime_ns != before_snaps[man_path]:
            chosen_man = man_path
            break
    if not chosen_man:
        raise SystemExit(
            f"gen_vendor_bindings: cached .agni missing in {cache_dir} for {module_name} ({target_profile})"
        )
    chosen_source = chosen_man.with_suffix("").with_suffix(".agni")
    # Prune stale older cache entries in this per-lib cache dir so misses never accumulate stale files.
    for old_man in cache_dir.glob(f"{prefix}*.manifest.toml"):
        if old_man != chosen_man:
            old_man.unlink(missing_ok=True)
            old_man.with_suffix("").with_suffix(".agni").unlink(missing_ok=True)
    return chosen_source


def render_lib(name, built_dir, agni, cimport_cache_root=None, target_profile="linux-x64", sysroot=None):
    target_profile, target_triple = vendor_c.normalize_target(target_profile)
    directory = VENDOR / name
    manifest = vendor_c.read_manifest(directory)
    recipe = vendor_c.read_recipe(directory)
    bind_path = directory / "bind.toml"
    if not bind_path.is_file():
        raise SystemExit(f"gen_vendor_bindings: missing {bind_path}")
    cfg = tomllib.loads(bind_path.read_text(encoding="utf-8"))
    module_name = cfg["module"]
    out_rel = cfg["out"]
    headers = cfg["headers"]
    built_path = Path(built_dir).resolve()
    include_dir = built_path / "include"
    if not include_dir.is_dir():
        raise SystemExit(f"gen_vendor_bindings: missing built headers at {include_dir} (run vendor_c.py build {name})")
    dep_include_dirs = [built_path.parent / dep / "include" for dep in recipe.get("deps", [])]
    missing_deps = [str(p) for p in dep_include_dirs if not p.is_dir()]
    if missing_deps:
        raise SystemExit(
            f"gen_vendor_bindings: {name} missing dep built headers: {', '.join(missing_deps)}"
        )

    prefix = vendor_c.symbol_prefix(manifest)
    cache_root = Path(cimport_cache_root) if cimport_cache_root else (REPO / ".agni" / "cimport" / "vendor-gen")
    umbrella_dir = cache_root / "umbrellas" / name
    umbrella = umbrella_dir / f"{name}_umbrella.h"
    write_if_changed(umbrella, "".join(f'#include "{h}"\n' for h in headers))
    lib_cache_dir = cache_root / name
    lib_cache_dir.mkdir(parents=True, exist_ok=True)

    sysroot_args = []
    if sysroot:
        sysroot_path = Path(sysroot).resolve()
        if not sysroot_path.is_dir():
            raise SystemExit(f"gen_vendor_bindings: --sysroot is not a directory: {sysroot}")
        # Validate target include roots exist in sysroot before invoking bind-c.
        vendor_c.sysroot_include_dirs(sysroot_path, target_triple)
        sysroot_args = ["--sysroot", str(sysroot_path)]

    cmd = [
        agni,
        "bind-c",
        "--cimport",
        "--header",
        umbrella.name,
        "--module",
        module_name,
        "--target",
        target_profile,
        "--caller-dir",
        str(umbrella_dir),
        "--cache-dir",
        str(lib_cache_dir),
        "--include",
        str(include_dir),
        *(arg for p in dep_include_dirs for arg in ("--include", str(p))),
        *sysroot_args,
        "--system-include",
        str(BIND_SYS),
        "--strip-prefix",
        prefix,
    ]
    for d in cfg.get("defines", []):
        cmd.extend(["--define", d])
    before_snaps = snapshot_cache_entries(lib_cache_dir, target_profile)
    res = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if res.returncode != 0:
        raise SystemExit(
            f"gen_vendor_bindings: agni bind-c --cimport failed for {name}:\n{res.stdout}\n{res.stderr}"
        )
    cached_source = find_cached_cimport_output(lib_cache_dir, target_profile, module_name, res.stdout, before_snaps)
    raw_text = cached_source.read_text(encoding="utf-8")

    want_fn = set(cfg.get("functions", []))
    want_ty = set(cfg.get("types", []))
    want_const = set(cfg.get("constants", []))
    seen_fn, seen_ty, seen_const = set(), set(), set()
    selected = []
    for kind, item_name, block in parse_blocks(raw_text):
        if kind == "function" and item_name in want_fn:
            seen_fn.add(item_name)
            selected.append((kind, item_name, block))
        elif kind == "type" and item_name in want_ty:
            seen_ty.add(item_name)
            selected.append((kind, item_name, block))
        elif kind == "constant" and item_name in want_const:
            seen_const.add(item_name)
            selected.append((kind, item_name, block))

    missing = []
    for label, want, seen in (
        ("functions", want_fn, seen_fn),
        ("types", want_ty, seen_ty),
        ("constants", want_const, seen_const),
    ):
        diff = sorted(want - seen)
        if diff:
            missing.append(f"{label}: {', '.join(diff)}")
    if missing:
        raise SystemExit(f"gen_vendor_bindings: {name}: allow-listed items not emitted: {'; '.join(missing)}")

    # Validate per-target allowlist: also check target-specific archive symbol prefix & format if built archive present.
    expected_archives = [f"{name}-{entry['name']}-{manifest['version']}.a" for entry in recipe.get("archive", [])]
    expected_archives.append(f"{name}-{manifest['version']}.a")
    for arch_name in expected_archives:
        arch_path = built_path / arch_name
        if arch_path.is_file():
            vendor_c.archive_info(arch_path, expected_target=target_triple)

    plain_types = compute_plain_types(selected)
    need_cstr = any(kind == "constant" and ": CStr =" in block for kind, _, block in selected)
    kept = []
    for kind, item_name, block in selected:
        if kind == "function":
            kept.append(add_docs(kind, item_name, add_link_library(block, name)))
        elif kind == "type":
            kept.append(add_docs(kind, item_name, add_capabilities(item_name, block, plain_types)))
        else:
            kept.append(add_docs(kind, item_name, block))

    header = (
        f"/// Generated by scripts/gen_vendor_bindings.py from third_party/vendor/{name}/bind.toml. Do not edit.\n"
        f"///\n"
        f"/// Layer: platform.\n"
        f"module {module_name};\n"
    )
    if need_cstr:
        header += "\nimport std::ffi::CStr;\n"
    rendered = header + "\n" + "\n\n".join(kept) + "\n"
    target = REPO / out_rel
    formatted = subprocess.run(
        [agni, "fmt", "--stdin", "--stdin-filepath", str(target)],
        input=rendered.encode("utf-8"),
        capture_output=True,
    )
    if formatted.returncode != 0:
        raise SystemExit(f"gen_vendor_bindings: fmt failed for {name}: {formatted.stderr.decode('utf-8', 'replace')}")
    return target, formatted.stdout.decode("utf-8")


def main(argv):
    args = list(argv)
    check = "--check" in args
    include_all_recipes = "--include-uncommitted" in args
    args = [a for a in args if a not in ("--check", "--include-uncommitted")]

    def pop_opt(flag):
        if flag in args:
            i = args.index(flag)
            if i + 1 >= len(args):
                raise SystemExit(f"{flag} requires a value")
            v = args[i + 1]
            del args[i : i + 2]
            return v
        return None

    agni = find_agni(pop_opt("--agni"))
    built_root = pop_opt("--built-root")
    built = pop_opt("--built")
    out_override = pop_opt("--out")
    cimport_cache = pop_opt("--cimport-cache")
    target_profile = pop_opt("--target") or "linux-x64"
    sysroot = pop_opt("--sysroot")
    if args == ["--all"]:
        all_specs = sorted(p.parent.name for p in VENDOR.glob("*/bind.toml"))
        if include_all_recipes or out_override:
            libs = all_specs
        else:
            libs = [
                name for name in all_specs
                if (REPO / tomllib.loads((VENDOR / name / "bind.toml").read_text(encoding="utf-8"))["out"]).is_file()
            ]
        if out_override:
            raise SystemExit("gen_vendor_bindings: --out cannot be combined with --all")
    elif len(args) == 1:
        libs = [args[0]]
    else:
        print(__doc__, file=sys.stderr)
        return 2

    if not libs:
        raise SystemExit("gen_vendor_bindings: no bind.toml entries found")

    for lib in libs:
        lib_built = Path(built) if built else (Path(built_root) / lib if built_root else None)
        if not lib_built:
            raise SystemExit("gen_vendor_bindings: pass --built DIR or --built-root DIR")
        out_path, rendered = render_lib(lib, lib_built, agni, cimport_cache, target_profile, sysroot=sysroot)
        if out_override:
            out_path = Path(out_override)
        label = str(out_path.relative_to(REPO)) if out_path.is_relative_to(REPO) else str(out_path)
        if check:
            existing = out_path.read_text(encoding="utf-8") if out_path.is_file() else ""
            if existing != rendered:
                diff = "".join(
                    difflib.unified_diff(
                        existing.splitlines(keepends=True),
                        rendered.splitlines(keepends=True),
                        fromfile=str(out_path),
                        tofile=f"{out_path} (generated)",
                    )
                )
                print(diff, file=sys.stderr)
                return 1
            print(f"gen_vendor_bindings: {label} ok")
        else:
            out_path.parent.mkdir(parents=True, exist_ok=True)
            out_path.write_text(rendered, encoding="utf-8", newline="\n")
            print(f"gen_vendor_bindings: wrote {label}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
