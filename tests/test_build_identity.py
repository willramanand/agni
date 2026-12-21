"""Audit the configured compiler identity against actual Ninja inputs and depfiles."""

from pathlib import Path
import re
import subprocess
import sys


def path(base, name):
    # Ninja prints shell-quoted inputs and unquoted dependency records.
    if name.startswith(("'", '"')) and name.endswith(name[0]):
        name = name[1:-1]
    return (base / name.replace("\\", "/")).resolve()


def source_controls(root):
    # Discover these independently of both Ninja and the identity manifest.
    # A missing dependency must fail even if both lists omit it.
    patterns = {
        "driver": ({".cc", ".cpp"}, r"^\s*(?:int|auto)\s+(?:Agni::)?RunFileAttempt\s*\("),
        "diagnostics": ({".inc"}, r"^\s*DIAGNOSTIC\s*\(\s*E0001\s*,"),
        "LLVM API": ({".def", ".inc"}, r"^\s*\w+\s*\(\s*(?:\w+\s*,\s*)?LLVMParseIRInContext2\s*\)"),
        "config": ({".in"}, r'^\s*#define\s+\w+\s+"@PROJECT_VERSION@"'),
    }
    found = {}
    for file in sorted(root.rglob("*")):
        for role, (suffixes, pattern) in patterns.items():
            if file.suffix in suffixes and file.is_file() and re.search(
                    pattern, file.read_text(encoding="utf-8"), re.M):
                if role in found:
                    raise SystemExit(f"Ambiguous {role} control: {found[role]} and {file}")
                found[role] = file
    if found.keys() != patterns.keys():
        raise SystemExit(f"Missing source controls: {sorted(patterns.keys() - found.keys())}")
    return found


def records(build, objects, lines, legacy):
    if not lines.strip():
        raise SystemExit("Ninja reported no dependency records")
    found = set()
    included = set()
    for block in lines.strip().split("\n\n"):
        header, *files = block.splitlines()
        name, _, status = header.partition(": #deps ")
        obj = path(build, name)
        if obj not in objects:
            continue
        if not status.endswith("(VALID)") or not files or len(files) != int(status.partition(",")[0]):
            raise SystemExit(f"Missing, empty or stale dependency record: {header}")
        found.add(obj)
        included.update(line.strip() for line in files)

    # Before CMake 3.29 Ninja's log excludes custom DEPFILE edges. The original
    # Clang depfile survives next to the runtime output on those versions.
    if legacy:
        for obj in objects - found:
            if not obj.is_relative_to(build / "generated/runtime"):
                continue
            dep = obj.with_suffix(".o.d")
            if not dep.exists() or dep.stat().st_mtime_ns < obj.stat().st_mtime_ns:
                continue
            rule = dep.read_text(encoding="utf-8").replace("\\\n", "")
            target, _, body = rule.partition(": ")
            if body.strip() and path(build, target.replace("\\ ", " ")) == obj:
                included.update(f.replace("\\ ", " ") for f in re.split(r"(?<!\\)\s+", body.strip()))
                found.add(obj)
    if objects != found:
        raise SystemExit(f"Missing dependency records for {sorted(objects - found)}")
    return {path(build, f) for f in included}


def main(ninja, build, legacy):
    source = Path(__file__).resolve().parents[1]

    def query(*args):
        return subprocess.check_output([ninja, "-C", build, "-t", *args], encoding="utf-8")

    # Limit the audit to the installed command. Other Ninja targets include test fixtures.
    graph = {path(build, name) for name in query("inputs", "agni").splitlines()}
    objects = {f for f in graph if f.suffix in (".obj", ".o")}
    if not objects:
        raise SystemExit("Ninja reported no reachable objects")
    deps = records(build, objects, query("deps"), legacy)
    if not deps:
        raise SystemExit("Ninja reported no included files")

    controls = source_controls(source / "src")
    generated = {build / "generated" / name for name in (
        "identity-context.txt", "identity-inputs.txt",
        "runtime/agni_asan_options.h", "natvis.inc", "runtime_objects.inc",
    )}
    for stem in ("build_id", "config"):
        headers = [f for f in deps if f.is_relative_to(build / "generated")
                   and f.stem == stem and f.suffix in (".h", ".hpp")]
        if len(headers) != 1:
            raise SystemExit(f"Expected one generated {stem} header in depfiles: {headers}")
        generated.update(headers)
    generated.update((build / "generated/formatter").glob("*/agni_fmt.h"))
    formatter = set((source / "tools/fmt-cx").glob("*.agni"))
    if source / "tools/fmt-cx/lib.agni" not in formatter or not formatter.issubset(graph):
        raise SystemExit("Ninja did not include the embedded formatter sources")
    # Ninja can hide configure inputs behind CMake's phony regeneration edges.
    # Check producers of the generated controls and headers independently.
    required = {source / name for name in (
        "CMakeLists.txt", "scripts/compiler_identity.cmake",
        "scripts/build_id.cmake", "scripts/link_command.cmake", "scripts/find_libclang.cmake",
        "scripts/embed_runtime.cmake", "scripts/embed_text.cmake",
    )}
    required.add(controls["config"])
    modules = source / "cmake"
    non_compiler = {modules / "Install.cmake", modules / "Quality.cmake"}
    non_compiler.update((modules / "tests").rglob("*.cmake"))
    production = set(modules.rglob("*.cmake")) - non_compiler
    if not production:
        raise SystemExit("No compiler CMake modules found")
    required.update(production)
    errors = []
    for f in sorted(graph | deps):
        if f.is_relative_to(build):
            if f not in generated and (f in deps or f.suffix not in (".o", ".obj", ".lib", ".a", ".exe", "")):
                errors.append(f"Unclassified generated input: {f}")
        elif f.is_relative_to(source):
            required.add(f)

    manifest = build / "generated/identity-inputs.txt"
    names = manifest.read_text(encoding="utf-8").splitlines()
    if names != sorted(set(names)) or any(Path(name).is_absolute() for name in names):
        errors.append("Expected sorted, unique, source-relative compiler inputs")
    inputs = {path(source, name) for name in names}
    for f in sorted(inputs):
        if (not f.is_file() or f.is_relative_to(build) or not f.is_relative_to(source) or f in non_compiler
                or f.relative_to(source).parts[0] in ("tests", "stdlib", "examples")
                or (f.relative_to(source).parts[0] == "tools" and f not in formatter)
                or f.suffix in (".o", ".obj", ".lib", ".a", ".exe")
                or (f.suffix == ".agni" and f not in formatter)):
            errors.append(f"Forbidden identity input: {f}")

    def missing(paths):
        return required - paths

    for f in sorted(missing(inputs)):
        origin = "inputs" if f in graph else "deps" if f in deps else "producer"
        errors.append(f"Uncovered ({origin}): {f.relative_to(source)}")
    if errors:
        raise SystemExit("\n".join(errors))
    # A broken scan that misses any class must not produce a green audit.
    for item, observed in ((controls["driver"], graph), (source / "tools/fmt-cx/lib.agni", graph),
                           (controls["diagnostics"], deps), (controls["LLVM API"], deps),
                           (controls["config"], required)):
        if item not in observed or missing(inputs - {item}) != {item}:
            raise SystemExit(f"Negative control failed: {item.relative_to(source)}")
    print(f"Covered {len(required)} inputs from {len(objects)} objects, {len(inputs)} manifest entries")


if __name__ == "__main__":
    main(sys.argv[1], Path(sys.argv[2]).resolve(), sys.argv[3] == "legacy")
