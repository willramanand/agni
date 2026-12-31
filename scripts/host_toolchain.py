"""Resolve a host toolchain pin or CI archive from cmake/HostToolchains.json."""
import argparse
import json
from pathlib import Path
import re

MANIFEST = Path(__file__).resolve().parents[1] / "cmake/HostToolchains.json"
ARCH_ALIASES = {
    "x64": "x64",
    "x86_64": "x64",
    "amd64": "x64",
    "arm64": "arm64",
    "aarch64": "arm64",
}


def normalize_arch(arch):
    key = arch.lower()
    if key not in ARCH_ALIASES:
        raise ValueError(f"unsupported host architecture {arch!r}")
    return ARCH_ALIASES[key]


def resolve_local(pins, host, arch="x64"):
    norm_arch = normalize_arch(arch)
    host_entry = pins.get("hosts", {}).get(host, {}).get(norm_arch)
    if host_entry:
        version = host_entry.get("local", "")
        python_min = host_entry.get("python_min", "3.11")
    elif norm_arch == "x64":
        version = pins["local"][host]
        python_min = "3.11"
    else:
        raise ValueError(f"missing {host}/{norm_arch} local toolchain pin")
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", version):
        raise ValueError(f"invalid local LLVM version {version!r} for {host}/{norm_arch}")
    return version, python_min


def resolve(pins, host, selection, arch="x64"):
    norm_arch = normalize_arch(arch)
    host_entry = pins.get("hosts", {}).get(host, {}).get(norm_arch, {})
    if norm_arch == "x64":
        shards = pins["linux_shards"]
    else:
        shards = host_entry.get("shards", [])
    if shards and (len(shards) != 2 or len(set(shards)) != 2):
        raise ValueError(f"two distinct {host}/{norm_arch} test shards are required")
    if selection == "release":
        version = host_entry.get("release", pins["release"] if norm_arch == "x64" else "")
    elif selection in ("shard-0", "shard-1") and host == "Linux":
        if not shards:
            raise ValueError(f"no {host}/{norm_arch} test shards are registered")
        version = shards[int(selection[-1])]
    else:
        version = selection
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", version):
        raise ValueError(f"unregistered CI release {version!r}")
    if host == "Linux" and norm_arch == "x64":
        if version not in shards:
            raise ValueError(f"unregistered CI release {version!r}")
    elif version not in pins.get("versions", {}):
        raise ValueError(f"unregistered CI release {version!r}")
    elif shards and version not in shards:
        raise ValueError(f"unregistered CI release {version!r}")
    entry = pins["versions"][version]
    if host not in entry["hosts"]:
        raise ValueError(f"missing {host}/{norm_arch} archive identity for LLVM {version}")
    host_arches = entry.get("host_arches")
    if host_arches is not None and norm_arch not in host_arches.get(host, ()):
        raise ValueError(f"LLVM {version} is not registered for {host}/{norm_arch}")
    if norm_arch == "x64":
        flat_key = host.lower() + "_sha256"
        if flat_key in entry:
            digest = entry.get(flat_key, "")
        else:
            digest = entry.get("archives", {}).get(host, {}).get("x64", {}).get("sha256", "")
    else:
        digest = entry.get("archives", {}).get(host, {}).get(norm_arch, {}).get("sha256", "")
    if not re.fullmatch(r"[0-9a-f]{64}", digest):
        raise ValueError(f"missing {host}/{norm_arch} archive identity for LLVM {version}")
    shard_index = shards.index(version) if version in shards else -1
    return version, digest, shard_index


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host", choices=("Linux", "Windows"))
    parser.add_argument("selection", help="local, release, shard-0, shard-1 or an explicit CI version")
    parser.add_argument("--arch", default="x64", help="host architecture (x64, arm64, x86_64, aarch64)")
    args = parser.parse_args()
    try:
        manifest = json.loads(MANIFEST.read_text(encoding="utf-8"))
        if args.selection == "local":
            print(*resolve_local(manifest, args.host, args.arch))
        else:
            print(*resolve(manifest, args.host, args.selection, args.arch))
    except (KeyError, ValueError) as error:
        parser.error(str(error))
