#!/usr/bin/env python3
"""First-party deterministic typed JNI binding generator for Agni Android builds.

Exit codes:
  0  Success
  2  CLI or I/O error
  3  Descriptor schema / validation error
  4  C header parse error
  5  Signature drift or unsupported/unsafe C export error
  6  --check detected output drift
"""

from __future__ import annotations

import argparse
import os
import sys
import tempfile
from pathlib import Path
from typing import List, Optional, Tuple

_HERE = Path(__file__).resolve().parent
if str(_HERE) not in sys.path:
    sys.path.insert(0, str(_HERE))

from c_parser import CParseError, parse_c_header
from descriptor import DescriptorError, load_descriptor
from emitters import generate_bundle
from verifier import VerificationError, verify_bindings


def _write_atomic(path: Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    data = content.encode("utf-8")
    fd, tmp_name = tempfile.mkstemp(prefix=".agni_bindgen_", dir=str(path.parent))
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        os.replace(tmp_name, path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def _check_file(path: Path, expected: str) -> bool:
    if not path.exists():
        return False
    return path.read_bytes() == expected.encode("utf-8")


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="agni_bindgen",
        description="Generate verified Kotlin/JNI bindings from descriptor + C11 header.",
    )
    p.add_argument("--descriptor", required=True, type=Path, help="Binding descriptor JSON (schema: 1)")
    p.add_argument("--header", required=True, type=Path, help="Compiler-produced C11 header (--emit-header)")
    p.add_argument("--kotlin-out", required=True, type=Path, help="Output directory for generated Kotlin facade")
    p.add_argument("--c-out", required=True, type=Path, help="Output directory for generated C JNI adapter")
    p.add_argument("--version-script-out", required=True, type=Path, help="Output path for linker version script")
    p.add_argument("--keep-rules-out", required=True, type=Path, help="Output path for R8/ProGuard keep rules")
    p.add_argument("--manifest-out", required=True, type=Path, help="Output path for deterministic binding manifest JSON")
    p.add_argument("--metadata", required=False, type=Path, help="Optional compiler C metadata JSON cross-check")
    p.add_argument("--check", action="store_true", help="Verify existing outputs match byte-for-byte without writing")
    return p


def main(argv: Optional[List[str]] = None) -> int:
    parser = build_arg_parser()
    try:
        args = parser.parse_args(argv)
    except SystemExit as exc:
        return 0 if exc.code == 0 else 2

    try:
        descriptor_bytes = args.descriptor.read_bytes()
    except OSError as exc:
        print(f"error: cannot read descriptor '{args.descriptor}': {exc}", file=sys.stderr)
        return 2

    try:
        header_bytes = args.header.read_bytes()
        header_text = header_bytes.decode("utf-8")
    except (OSError, UnicodeDecodeError) as exc:
        print(f"error: cannot read C header '{args.header}': {exc}", file=sys.stderr)
        return 2

    try:
        desc = load_descriptor(args.descriptor)
    except DescriptorError as exc:
        print(f"error[descriptor]: {exc}", file=sys.stderr)
        return 3

    try:
        unit = parse_c_header(header_text)
    except CParseError as exc:
        print(f"error[c-parse]: {exc}", file=sys.stderr)
        return 4

    try:
        report = verify_bindings(desc, unit, metadata_path=args.metadata)
    except VerificationError as exc:
        for issue in exc.issues:
            print(f"error[verify]: {issue}", file=sys.stderr)
        return 5

    bundle = generate_bundle(
        desc=desc,
        report=report,
        descriptor_bytes=descriptor_bytes,
        header_bytes=header_bytes,
        header_include_name=args.header.name,
    )

    outputs: List[Tuple[Path, str]] = [
        (args.kotlin_out / bundle.kotlin_rel_path, bundle.kotlin_source),
        (args.c_out / bundle.c_rel_path, bundle.c_source),
        (args.version_script_out, bundle.version_script),
        (args.keep_rules_out, bundle.keep_rules),
        (args.manifest_out, bundle.manifest_json),
    ]

    if args.check:
        drifted = [str(p) for p, content in outputs if not _check_file(p, content)]
        if drifted:
            for d in drifted:
                print(f"error[drift]: output out of date or missing: {d}", file=sys.stderr)
            return 6
        return 0

    try:
        for path, content in outputs:
            _write_atomic(path, content)
    except OSError as exc:
        print(f"error[io]: failed writing outputs: {exc}", file=sys.stderr)
        return 2

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
