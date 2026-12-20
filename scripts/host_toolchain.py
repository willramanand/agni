"""Resolve a CI archive from the same LLVM release keys used by CMake."""
import argparse
import json
from pathlib import Path
import re

MANIFEST = Path(__file__).resolve().parents[1] / "cmake/HostToolchains.json"


def resolve(pins, host, selection):
    shards = pins["linux_shards"]
    if len(shards) != 2 or len(set(shards)) != 2:
        raise ValueError("two distinct Linux test shards are required")
    if selection == "release":
        version = pins["release"]
    elif selection in ("shard-0", "shard-1") and host == "Linux":
        version = shards[int(selection[-1])]
    else:
        version = selection
    if version not in shards or not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", version):
        raise ValueError(f"unregistered CI release {version!r}")
    entry = pins["versions"][version]
    digest = entry.get(host.lower() + "_sha256", "")
    if host not in entry["hosts"] or not re.fullmatch(r"[0-9a-f]{64}", digest):
        raise ValueError(f"missing {host} archive identity for LLVM {version}")
    return version, digest, shards.index(version)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host", choices=("Linux", "Windows"))
    parser.add_argument("selection", help="release, shard-0, shard-1 or an explicit CI version")
    args = parser.parse_args()
    try:
        print(*resolve(json.loads(MANIFEST.read_text(encoding="utf-8")), args.host, args.selection))
    except (KeyError, ValueError) as error:
        parser.error(str(error))
