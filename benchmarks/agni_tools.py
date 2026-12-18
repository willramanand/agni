"""Compiler and A/B input selection shared by the standalone benchmark drivers."""
from __future__ import annotations

import os
import re
from pathlib import Path


def arguments(parser, *, paired=False):
    parser.add_argument("--agni", metavar="PATH", help="Agni executable (default AGNI_BIN, local build, then PATH)")
    if paired:
        parser.add_argument("--agni-variant", action="append", default=[], metavar="NAME=PATH",
                            help="also build an agni_<name> variant with this Agni executable")
        parser.add_argument("--agni-exe", action="append", default=[], metavar="NAME=PATH",
                            help="use an existing benchmark executable for the named Agni series")


def runnable(path: Path) -> bool:
    return path.is_file() and os.access(path, os.X_OK)


def selected(parser, flag: str, value: str) -> Path:
    path = Path(value).resolve()
    if not value or not runnable(path):
        parser.error(f"{flag} needs an existing executable file, got {value!r}")
    return path


def compiler(parser, root: Path, explicit: str | None) -> Path:
    # A failed explicit selection must not accidentally benchmark a different checkout.
    if explicit is not None:
        return selected(parser, "--agni", explicit)
    if "AGNI_BIN" in os.environ:
        return selected(parser, "AGNI_BIN", os.environ["AGNI_BIN"])
    exe = "agni.exe" if os.name == "nt" else "agni"
    for sub in ("build-release", "build/Release", "build", "build/Debug"):
        candidate = root / sub / exe
        if runnable(candidate):
            return candidate.resolve()
    for entry in os.environ.get("PATH", "").split(os.pathsep):
        directory = Path(entry.strip('"'))
        if directory.is_absolute() and runnable(directory / exe):
            return (directory / exe).resolve()
    parser.error("agni not found, pass --agni PATH or set AGNI_BIN")


def series(parser, label: str) -> str:
    # The JSON series names are part of the historical result schema. Convert only
    # at the CLI boundary so ratios and cached build manifests remain comparable.
    if label == "agni" or re.fullmatch(r"agni_[A-Za-z0-9_][A-Za-z0-9_.-]*", label):
        return "crux" + label[4:]
    if label.startswith(("crux", "agni")):
        parser.error(f"invalid implementation {label!r}, use agni or agni_<name>")
    return label


def alternatives(parser, args, *, remote=False):
    variants, prebuilt = {}, {}
    for flag, specs, outputs in (("--agni-variant", args.agni_variant, variants),
                                 ("--agni-exe", args.agni_exe, prebuilt)):
        for spec in specs:
            name, _, value = spec.partition("=")
            label = series(parser, name)
            if not label.startswith("crux_") and not (label == "crux" and outputs is prebuilt and not remote):
                parser.error(f"{flag} needs an Agni series name, got {name!r}")
            if label in variants or label in prebuilt:
                parser.error(f"duplicate Agni series {name!r}")
            outputs[label] = selected(parser, flag, value)
    return variants, prebuilt


def requested(parser, labels: str, known):
    result = []
    for label in (part.strip() for part in labels.split(",")):
        key = series(parser, label)
        if key not in known or key in result:
            parser.error(f"unknown or duplicate --impls entry {label!r}")
        result.append(key)
    return result
