"""Build the pinned std libraries beside agni. Offline unless --fetch is given."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import vendor_c  # noqa: E402

# ngtcp2 needs the installed headers from the sibling aws-lc build. std does not use curl.
LIBRARIES = ("argon2", "aws-lc", "blake3", "c-ares", "llhttp", "lz4", "nghttp2", "ngtcp2",
             "sqlite", "zlib-ng", "zstd")

# Target profile -> (triple, default_abi, default_crt, obj_format, machine_id, machine_name)
TARGET_METADATA = {
    "linux-x64": ("x86_64-unknown-linux-gnu", "sysv", "glibc", "elf", 62, "EM_X86_64"),
    "linux-arm64": ("aarch64-unknown-linux-gnu", "aapcs64", "glibc", "elf", 183, "EM_AARCH64"),
    "windows-x64": ("x86_64-pc-windows-msvc", "msvc", "msvc", "coff", 0x8664, "IMAGE_FILE_MACHINE_AMD64"),
    "windows-x64-gnu": ("x86_64-w64-windows-gnu", "gnu", "ucrt", "coff", 0x8664, "IMAGE_FILE_MACHINE_AMD64"),
    "windows-arm64": ("aarch64-pc-windows-msvc", "msvc", "msvc", "coff", 0xAA64, "IMAGE_FILE_MACHINE_ARM64"),
}
TRIPLE_TO_PROFILE = {spec[0]: prof for prof, spec in TARGET_METADATA.items()}

_FORBIDDEN_UCRT_DIRECTIVE_RE = re.compile(
    r"[-/](?:DEFAULTLIB):\"?(?:libcmt\w*|msvcrt\w*|libcpmt\w*|msvcprt\w*|oldnames)(?:\.lib)?\"?"
    r"|[-/]FAILIFMISMATCH:RuntimeLibrary=\w+",
    re.IGNORECASE,
)


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        while chunk := fh.read(1024 * 1024):
            digest.update(chunk)
    return digest.hexdigest()


def resolve_target_spec(target: str | None, abi: str | None = None, crt: str | None = None):
    """Return dict {profile, triple, abi, crt, format, machineId, machineName} or None when host default."""
    if not target and not abi and not crt:
        return None
    if not target:
        raise vendor_c.Refused("--abi/--crt require --target <profile>")
    s = target.strip()
    if s in TARGET_METADATA:
        profile = s
        triple, def_abi, def_crt, fmt, mach_id, mach_name = TARGET_METADATA[profile]
    elif s in TRIPLE_TO_PROFILE:
        profile = TRIPLE_TO_PROFILE[s]
        triple, def_abi, def_crt, fmt, mach_id, mach_name = TARGET_METADATA[profile]
    else:
        prof, tri = vendor_c.normalize_target(s)
        if prof in TARGET_METADATA:
            profile = prof
            triple = tri
            _, def_abi, def_crt, fmt, mach_id, mach_name = TARGET_METADATA[profile]
        else:
            profile, triple = prof, tri
            def_abi, def_crt, fmt, mach_id, mach_name = "default", "default", "other", 0, "UNKNOWN"
    eff_abi = (abi or def_abi).strip()
    eff_crt = (crt or def_crt).strip()
    if not eff_abi or not eff_crt or any(ch.isspace() for ch in eff_abi + eff_crt):
        raise vendor_c.Refused(f"invalid --abi/--crt values: abi={eff_abi!r} crt={eff_crt!r}")
    if profile == "windows-x64-gnu" and eff_crt.lower() == "msvc":
        raise vendor_c.Refused("windows-x64-gnu cannot use CRT 'msvc' (expected 'ucrt')")
    if profile == "windows-x64" and eff_crt.lower() == "ucrt" and eff_abi.lower() == "gnu":
        raise vendor_c.Refused("use profile 'windows-x64-gnu' for GNU/UCRT instead of 'windows-x64'")
    return {
        "profile": profile,
        "triple": triple,
        "abi": eff_abi,
        "crt": eff_crt,
        "format": fmt,
        "machineId": mach_id,
        "machineName": mach_name,
    }


def _inspect_coff_member(payload: bytes, expected_machine: int, crt: str, label: str) -> None:
    if len(payload) < 20:
        raise vendor_c.Refused(f"truncated COFF member in {label}")
    sig1, sig2 = struct.unpack_from("<HH", payload, 0)
    if sig1 == 0 and sig2 == 0xFFFF:
        imp_machine = struct.unpack_from("<H", payload, 6)[0]
        if imp_machine != expected_machine:
            raise vendor_c.Refused(
                f"COFF import machine mismatch in {label}: got 0x{imp_machine:04x}, expected 0x{expected_machine:04x}"
            )
        return
    machine, num_sections, _ts, _sym_ptr, _num_syms, opt_size, _chars = struct.unpack_from("<HHIIIHH", payload, 0)
    if machine != expected_machine:
        raise vendor_c.Refused(
            f"COFF machine mismatch in {label}: got 0x{machine:04x}, expected 0x{expected_machine:04x}"
        )
    if crt.lower() == "ucrt":
        sec_off = 20 + opt_size
        for i in range(num_sections):
            off = sec_off + i * 40
            if off + 40 > len(payload):
                raise vendor_c.Refused(f"truncated COFF section table in {label}")
            name = payload[off:off + 8].split(b"\x00", 1)[0].decode("ascii", errors="replace")
            if name == ".drectve":
                size_raw = struct.unpack_from("<I", payload, off + 16)[0]
                ptr_raw = struct.unpack_from("<I", payload, off + 20)[0]
                if ptr_raw + size_raw > len(payload):
                    raise vendor_c.Refused(f"truncated .drectve in {label}")
                text = payload[ptr_raw:ptr_raw + size_raw].decode("utf-8", errors="replace")
                bad = _FORBIDDEN_UCRT_DIRECTIVE_RE.search(text)
                if bad:
                    raise vendor_c.Refused(
                        f"MSVC directive {bad.group(0)!r} forbidden in UCRT target archive {label}"
                    )


def verify_vendor_archive_for_target(archive_path: Path, spec: dict) -> dict:
    """Strictly verify archive member machine headers & CRT directives against target spec."""
    raw = archive_path.read_bytes()
    if len(raw) < 8 or raw[:8] != b"!<arch>\n":
        raise vendor_c.Refused(f"invalid ar archive magic in {archive_path}")
    pos = 8
    strtab = b""
    member_count = 0
    while pos < len(raw):
        if pos + 60 > len(raw):
            raise vendor_c.Refused(f"truncated ar header in {archive_path}")
        hdr = raw[pos:pos + 60]
        if hdr[58:60] != b"`\n":
            raise vendor_c.Refused(f"corrupt ar header terminator in {archive_path}")
        raw_name = hdr[:16].decode("ascii", errors="replace").strip()
        try:
            size = int(hdr[48:58].decode("ascii").strip())
        except ValueError as exc:
            raise vendor_c.Refused(f"invalid ar member size in {archive_path}") from exc
        data_start = pos + 60
        data_end = data_start + size
        if data_end > len(raw):
            raise vendor_c.Refused(f"truncated ar member {raw_name!r} in {archive_path}")
        payload = raw[data_start:data_end]
        pos = data_end + (size & 1)
        if raw_name in ("/", "/SYM64/", "SYMDEF", "SYMDEF SORTED"):
            continue
        if raw_name == "//":
            strtab = payload
            continue
        if raw_name.startswith("/") and raw_name[1:].isdigit():
            offset = int(raw_name[1:])
            end = strtab.find(b"/\n", offset)
            if end < 0:
                end = strtab.find(b"\n", offset)
            name = strtab[offset:end if end >= 0 else len(strtab)].decode("utf-8", errors="replace").rstrip("/")
        else:
            name = raw_name.rstrip("/")
        label = f"{archive_path.name}({name})"
        if spec["format"] == "elf":
            if len(payload) < 20 or payload[:4] != b"\x7fELF" or payload[4] != 2 or payload[5] != 1:
                raise vendor_c.Refused(
                    f"expected ELF64 LSB member in {label} for target {spec['profile']}"
                )
            e_machine = struct.unpack_from("<H", payload, 18)[0]
            if e_machine != spec["machineId"]:
                raise vendor_c.Refused(
                    f"ELF machine mismatch in {label}: got {e_machine}, expected {spec['machineId']} ({spec['machineName']})"
                )
        elif spec["format"] == "coff":
            if payload[:4] == b"\x7fELF":
                raise vendor_c.Refused(f"ELF object in COFF archive {label} for target {spec['profile']}")
            _inspect_coff_member(payload, spec["machineId"], spec["crt"], label)
        member_count += 1
    if member_count == 0:
        raise vendor_c.Refused(f"empty archive {archive_path}")
    return {
        "name": archive_path.name,
        "size": archive_path.stat().st_size,
        "sha256": _sha256_file(archive_path),
        "memberCount": member_count,
        "machine": spec["machineName"],
        "machineVerified": spec["format"] in ("elf", "coff"),
        "crtVerified": spec["format"] == "coff" and spec["crt"].lower() == "ucrt" or spec["format"] == "elf",
    }


def build_provenance_doc(
    directory: Path,
    dest_dir: Path,
    archives: list[str],
    spec: dict,
    *,
    compiler: str = "",
    compiler_version: str = "",
    archiver: str = "",
    flags: list[str] | None = None,
    source_pin: str = "",
) -> dict:
    """Validate staged archives against target spec and construct PROVENANCE.json dict."""
    manifest = vendor_c.read_manifest(directory)
    archive_records = [
        verify_vendor_archive_for_target(dest_dir / name, spec)
        for name in archives
    ]
    return {
        "schema": 1,
        "library": manifest["name"],
        "version": manifest["version"],
        "sourceUrl": manifest["url"],
        "sourceSha256": manifest["sha256"],
        "sourcePin": source_pin or f"{manifest['name']}@{manifest['version']}",
        "recipeDigest": vendor_c.recipe_digest(directory),
        "profile": spec["profile"],
        "triple": spec["triple"],
        "abi": spec["abi"],
        "crt": spec["crt"],
        "compiler": compiler or "clang",
        "compilerVersion": compiler_version,
        "archiver": archiver or "llvm-ar",
        "flags": list(flags or ()),
        "archives": archive_records,
        "notice": "NOTICE.txt",
        "license": manifest["license"],
        "licenseSha256": manifest["license_sha256"],
    }


def format_target_marker(spec: dict) -> str:
    return f"{spec['profile']} {spec['triple']} {spec['abi']} {spec['crt']}\n"


def _compiler_version_str(clang_bin: str | None) -> str:
    if not clang_bin:
        return ""
    try:
        proc = subprocess.run(
            [clang_bin, "--version"],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=15,
        )
        if proc.returncode == 0 and proc.stdout.strip():
            return proc.stdout.splitlines()[0].strip()
    except (OSError, subprocess.SubprocessError):
        pass
    return ""


def checked_stat(path):
    info = path.lstat()
    if stat.S_ISLNK(info.st_mode) or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        raise vendor_c.Refused(f"refusing to replace link or reparse point {path}")
    return info


def _expected_metadata(directory: Path, target=None, abi=None, crt=None):
    spec = resolve_target_spec(target, abi=abi, crt=crt)
    # Use base layout for native/vendor_c compatibility, then override TARGET when spec is given.
    base_target = None if (spec and spec["profile"] == "windows-x64-gnu") else (spec["profile"] if spec else None)
    manifest, archives, metadata = vendor_c.stage_layout(directory, target=base_target)
    if spec:
        metadata["TARGET"] = format_target_marker(spec)
        metadata["RECIPE"] = f"{vendor_c.recipe_digest(directory)}\n"
    return manifest, archives, metadata, spec


def check_stage(stage, target=None, abi=None, crt=None):
    """Only a pinned recipe can identify managed files. Never trust the old ARCHIVES list."""
    if not stat.S_ISDIR(checked_stat(stage).st_mode):
        raise vendor_c.Refused(f"expected directory {stage}")
    for lib in stage.iterdir():
        if lib.name not in LIBRARIES or not stat.S_ISDIR(checked_stat(lib).st_mode):
            raise vendor_c.Refused(f"unexpected entry {lib}")
        _, archives, metadata, spec = _expected_metadata(vendor_c.VENDOR / lib.name, target=target, abi=abi, crt=crt)
        expected = set(archives) | set(metadata.keys())
        if spec:
            expected.add("PROVENANCE.json")
        for item in lib.iterdir():
            info = checked_stat(item)
            if item.name not in expected or not stat.S_ISREG(info.st_mode):
                raise vendor_c.Refused(f"unexpected entry {item}")
            if item.name in metadata:
                content = metadata[item.name].encode("utf-8")
                if info.st_size != len(content) or item.read_bytes() != content:
                    raise vendor_c.Refused(f"modified stage metadata {item}")
            elif item.name == "PROVENANCE.json" and spec:
                try:
                    prov = json.loads(item.read_text(encoding="utf-8"))
                except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
                    raise vendor_c.Refused(f"invalid PROVENANCE.json in {lib}: {exc}") from exc
                for key, exp in (
                    ("profile", spec["profile"]),
                    ("triple", spec["triple"]),
                    ("abi", spec["abi"]),
                    ("crt", spec["crt"]),
                ):
                    if prov.get(key) != exp:
                        raise vendor_c.Refused(
                            f"PROVENANCE.json {key} mismatch in {lib}: got {prov.get(key)!r}, expected {exp!r}"
                        )
            expected.remove(item.name)
        if expected:
            raise vendor_c.Refused(f"incomplete stage {lib}")


def check_destination(stage, target=None, abi=None, crt=None):
    previous = stage.with_suffix(".previous")
    if os.path.lexists(previous):
        raise vendor_c.Refused(f"previous stage still present at {previous}")
    if os.path.lexists(stage):
        check_stage(stage, target=target, abi=abi, crt=crt)
    return previous


def publish(candidate, stage, target=None, abi=None, crt=None):
    previous = check_destination(stage, target=target, abi=abi, crt=crt)
    if not stage.exists():
        candidate.rename(stage)
        return
    stage.rename(previous)
    try:
        check_stage(previous, target=target, abi=abi, crt=crt)
        candidate.rename(stage)
    except (OSError, vendor_c.Refused, UnicodeError):
        previous.rename(stage)
        raise
    shutil.rmtree(previous)


def _stage_built_for_spec(directory: Path, built_dir: Path, candidate_root: Path, spec: dict, *,
                          clang: str | None = None, ar: str | None = None, source_pin: str = "") -> Path:
    """Stage one already-built vendor library with strict target/ABI/CRT verification and provenance."""
    manifest, archives, metadata, _ = _expected_metadata(
        directory, target=spec["profile"], abi=spec["abi"], crt=spec["crt"]
    )
    if (built_dir / ".sanitized").exists():
        raise vendor_c.Refused(f"stage {manifest['name']}: refusing to stage --sanitize archives from {built_dir}")
    missing = [str(built_dir / archive) for archive in archives if not (built_dir / archive).is_file()]
    if missing:
        raise vendor_c.Refused(f"stage {manifest['name']}: not built: {', '.join(missing)}")
    target_marker = built_dir / ".target"
    if target_marker.is_file():
        parts = target_marker.read_text(encoding="utf-8").strip().split()
        if not parts:
            raise vendor_c.Refused(f"stage {manifest['name']}: empty .target marker in {built_dir}")
        built_prof = parts[0]
        built_triple = parts[1] if len(parts) >= 2 else ""
        if built_triple and built_triple != spec["triple"]:
            raise vendor_c.Refused(
                f"stage {manifest['name']}: built triple {built_triple!r} does not match expected {spec['triple']!r}"
            )
        if built_prof != spec["profile"] and not (
            spec["profile"] == "windows-x64-gnu" and built_triple == "x86_64-w64-windows-gnu"
        ):
            raise vendor_c.Refused(
                f"stage {manifest['name']}: built for {built_prof!r}, expected {spec['profile']!r}"
            )
        if len(parts) >= 4 and parts[3] != spec["crt"]:
            raise vendor_c.Refused(
                f"stage {manifest['name']}: built CRT {parts[3]!r} does not match expected {spec['crt']!r}"
            )

    dest = candidate_root / spec["profile"] / manifest["name"]
    dest.mkdir(parents=True, exist_ok=True)
    for archive in archives:
        verify_vendor_archive_for_target(built_dir / archive, spec)
        shutil.copyfile(built_dir / archive, dest / archive)
    for filename, content in metadata.items():
        (dest / filename).write_bytes(content.encode("utf-8"))
    recipe = vendor_c.read_recipe(directory)
    prov = build_provenance_doc(
        directory,
        dest,
        archives,
        spec,
        compiler=clang or "clang",
        compiler_version=_compiler_version_str(clang),
        archiver=ar or "llvm-ar",
        flags=list(recipe.get("flags", ())),
        source_pin=source_pin,
    )
    (dest / "PROVENANCE.json").write_text(
        json.dumps(prov, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n"
    )
    return dest


def stage_std(build_dir, cache, fetch, target=None, sysroot=None, clang=None, ar=None, libs=None, asm=None,
              abi=None, crt=None, source_pin=""):
    vendor_c.build_workers()
    spec = resolve_target_spec(target, abi=abi, crt=crt)
    profile = spec["profile"] if spec else None
    triple = spec["triple"] if spec else None
    selected = list(libs) if libs else list(LIBRARIES)
    for name in selected:
        if name not in LIBRARIES:
            raise vendor_c.Refused(f"unknown std vendor library: {name!r}")
    # Preserve native flat layout (`<build_dir>/vendor-stage/<lib>`) when no target
    # is specified; isolate target-qualified stages under `vendor-stage/<profile>/<lib>`.
    base_stage = build_dir / "vendor-stage"
    stage = (base_stage / profile) if profile else base_stage
    if profile:
        base_stage.mkdir(parents=True, exist_ok=True)
    check_destination(stage, target=target, abi=abi, crt=crt)
    for name in selected:
        directory = str(vendor_c.VENDOR / name)
        vendor_c.check(directory, cache)
        vendor_c.fetch(directory, cache, offline=not fetch)
    build_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=build_dir, prefix="build-vendors-") as work:
        candidate_root = Path(work) / "vendor-stage"
        candidate = (candidate_root / profile) if profile else candidate_root
        for name in selected:
            directory = vendor_c.VENDOR / name
            if spec or sysroot or clang or ar or asm is not None:
                vendor_c.build(str(directory), Path(work) / name, cache, target=triple, clang=clang, ar=ar,
                               asm=asm, sysroot=sysroot)
                if spec:
                    _stage_built_for_spec(
                        directory,
                        Path(work) / name,
                        candidate_root,
                        spec,
                        clang=clang,
                        ar=ar,
                        source_pin=source_pin,
                    )
                else:
                    vendor_c.stage(str(directory), Path(work) / name, candidate_root, target=triple)
            else:
                vendor_c.build(str(directory), Path(work) / name, cache)
                vendor_c.stage(str(directory), Path(work) / name, candidate_root)
        publish(candidate, stage, target=target, abi=abi, crt=crt)
    print(f"stage_vendors: staged {len(selected)} libraries in {stage}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_dir", type=Path, help="build directory containing agni")
    parser.add_argument("--cache", type=Path, help="archive cache (default BUILD_DIR/vendor-cache)")
    parser.add_argument("--fetch", action="store_true", help="download missing archives from their pinned URLs")
    parser.add_argument("--target", help="target profile or LLVM triple (stages under vendor-stage/<profile>/)")
    parser.add_argument("--abi", help="explicit target ABI tag recorded in TARGET and PROVENANCE.json")
    parser.add_argument("--crt", help="explicit target CRT/libc tag recorded in TARGET and PROVENANCE.json (e.g. glibc, ucrt, msvc)")
    parser.add_argument("--source-pin", default="", help="optional source pin identifier recorded in PROVENANCE.json")
    parser.add_argument("--sysroot", type=Path, help="explicit target sysroot directory for cross builds")
    parser.add_argument("--clang", help="explicit clang executable path")
    parser.add_argument("--ar", help="explicit llvm-ar executable path")
    parser.add_argument("--libs", help="comma-separated subset of std vendor libraries to stage")
    parser.add_argument("--no-asm", action="store_true", help="disable pre-generated asm sources")
    args = parser.parse_args()
    libs = [part.strip() for part in args.libs.split(",") if part.strip()] if args.libs else None
    try:
        stage_std(args.build_dir, args.cache or args.build_dir / "vendor-cache", args.fetch,
                  target=args.target, sysroot=args.sysroot, clang=args.clang, ar=args.ar,
                  libs=libs, asm=False if args.no_asm else None,
                  abi=args.abi, crt=args.crt, source_pin=args.source_pin)
    except (vendor_c.Refused, OSError, UnicodeError) as error:
        print(f"stage_vendors: error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
