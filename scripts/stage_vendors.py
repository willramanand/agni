"""Build the pinned std libraries beside agni. Offline unless --fetch is given."""
import argparse
import os
from pathlib import Path
import shutil
import stat
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import vendor_c  # noqa: E402

# ngtcp2 needs the installed headers from the sibling aws-lc build. std does not use curl.
LIBRARIES = ("argon2", "aws-lc", "blake3", "c-ares", "llhttp", "lz4", "nghttp2", "ngtcp2",
             "sqlite", "zlib-ng", "zstd")


def checked_stat(path):
    info = path.lstat()
    if stat.S_ISLNK(info.st_mode) or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        raise vendor_c.Refused(f"refusing to replace link or reparse point {path}")
    return info


def check_stage(stage, target=None):
    """Only a pinned recipe can identify managed files. Never trust the old ARCHIVES list."""
    if not stat.S_ISDIR(checked_stat(stage).st_mode):
        raise vendor_c.Refused(f"expected directory {stage}")
    for lib in stage.iterdir():
        if lib.name not in LIBRARIES or not stat.S_ISDIR(checked_stat(lib).st_mode):
            raise vendor_c.Refused(f"unexpected entry {lib}")
        _, archives, metadata = vendor_c.stage_layout(vendor_c.VENDOR / lib.name, target=target)
        expected = set(archives) | metadata.keys()
        for item in lib.iterdir():
            info = checked_stat(item)
            if item.name not in expected or not stat.S_ISREG(info.st_mode):
                raise vendor_c.Refused(f"unexpected entry {item}")
            if item.name in metadata:
                content = metadata[item.name].encode("utf-8")
                if info.st_size != len(content) or item.read_bytes() != content:
                    raise vendor_c.Refused(f"modified stage metadata {item}")
            expected.remove(item.name)
        if expected:
            raise vendor_c.Refused(f"incomplete stage {lib}")


def check_destination(stage, target=None):
    previous = stage.with_suffix(".previous")
    if os.path.lexists(previous):
        raise vendor_c.Refused(f"previous stage still present at {previous}")
    if os.path.lexists(stage):
        check_stage(stage, target=target)
    return previous


def publish(candidate, stage, target=None):
    previous = check_destination(stage, target=target)
    if not stage.exists():
        candidate.rename(stage)
        return
    stage.rename(previous)
    try:
        check_stage(previous, target=target)
        candidate.rename(stage)
    except (OSError, vendor_c.Refused, UnicodeError):
        previous.rename(stage)
        raise
    shutil.rmtree(previous)


def stage_std(build_dir, cache, fetch, target=None, sysroot=None, clang=None, ar=None, libs=None, asm=None):
    vendor_c.build_workers()
    profile, triple = vendor_c.normalize_target(target) if target else (None, None)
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
    check_destination(stage, target=target)
    for name in selected:
        directory = str(vendor_c.VENDOR / name)
        vendor_c.check(directory, cache)
        vendor_c.fetch(directory, cache, offline=not fetch)
    build_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=build_dir, prefix="build-vendors-") as work:
        candidate_root = Path(work) / "vendor-stage"
        candidate = (candidate_root / profile) if profile else candidate_root
        for name in selected:
            directory = str(vendor_c.VENDOR / name)
            if target or sysroot or clang or ar or asm is not None:
                vendor_c.build(directory, Path(work) / name, cache, target=triple, clang=clang, ar=ar,
                               asm=asm, sysroot=sysroot)
                vendor_c.stage(directory, Path(work) / name, candidate_root, target=triple)
            else:
                vendor_c.build(directory, Path(work) / name, cache)
                vendor_c.stage(directory, Path(work) / name, candidate_root)
        publish(candidate, stage, target=target)
    print(f"stage_vendors: staged {len(selected)} libraries in {stage}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_dir", type=Path, help="build directory containing agni")
    parser.add_argument("--cache", type=Path, help="archive cache (default BUILD_DIR/vendor-cache)")
    parser.add_argument("--fetch", action="store_true", help="download missing archives from their pinned URLs")
    parser.add_argument("--target", help="target profile or LLVM triple (stages under vendor-stage/<profile>/)")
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
                  libs=libs, asm=False if args.no_asm else None)
    except (vendor_c.Refused, OSError, UnicodeError) as error:
        print(f"stage_vendors: error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
