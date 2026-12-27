"""Test-Perf P05: Immutable shared fixture registry, atomic generation publish, and safe cloning."""

from __future__ import annotations

from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import threading
import time
from typing import Callable


class FixtureError(RuntimeError):
    """Raised on fixture publication, integrity, symlink, or lease violations."""


@dataclass(frozen=True)
class FixtureRecipe:
    name: str
    producer: str
    recipe_version: str
    toolchain_digest: str
    variant: str
    inputs: dict[str, str]  # logical path -> sha256 hex digest

    def key(self) -> str:
        canonical = json.dumps(
            {
                "name": self.name,
                "producer": self.producer,
                "recipe_version": self.recipe_version,
                "toolchain_digest": self.toolchain_digest,
                "variant": self.variant,
                "inputs": dict(sorted(self.inputs.items())),
            },
            sort_keys=True,
            separators=(",", ":"),
        ).encode("utf-8")
        return hashlib.sha256(canonical).hexdigest()[:24]


def _hash_tree(root: Path) -> dict[str, str]:
    """Compute sorted relative-path -> sha256 inventory; reject symlinks and traversal."""
    inventory: dict[str, str] = {}
    root_resolved = root.resolve()
    for dirpath, dirnames, filenames in os.walk(root_resolved, followlinks=False):
        dirnames.sort()
        filenames.sort()
        cur = Path(dirpath)
        for dname in dirnames:
            dpath = cur / dname
            if dpath.is_symlink():
                raise FixtureError(f"unsafe symlink directory in fixture: {dpath}")
        for fname in filenames:
            fpath = cur / fname
            if fpath.is_symlink():
                raise FixtureError(f"unsafe symlink file in fixture: {fpath}")
            rel = fpath.relative_to(root_resolved).as_posix()
            if rel.startswith("..") or "/../" in rel:
                raise FixtureError(f"invalid relative path in fixture: {rel}")
            inventory[rel] = hashlib.sha256(fpath.read_bytes()).hexdigest()
    return inventory


def _set_tree_readonly(root: Path, readonly: bool) -> None:
    for dirpath, dirnames, filenames in os.walk(root, topdown=False):
        for fname in filenames:
            p = Path(dirpath) / fname
            try:
                mode = p.stat().st_mode
                if readonly:
                    os.chmod(p, mode & ~stat.S_IWRITE)
                else:
                    os.chmod(p, mode | stat.S_IWRITE)
            except OSError:
                pass


class FixtureRegistry:
    """Key-addressed immutable fixture store with single-producer publication and verified cloning."""

    def __init__(self, store_root: Path) -> None:
        self.store_root = Path(store_root).resolve()
        self.store_root.mkdir(parents=True, exist_ok=True)
        self._lock = threading.Lock()
        self._key_locks: dict[str, threading.Lock] = {}
        self._active_leases: dict[str, int] = {}
        self.builds_performed = 0
        self.hits = 0

    def _lock_for_key(self, key: str) -> threading.Lock:
        with self._lock:
            lk = self._key_locks.get(key)
            if lk is None:
                lk = threading.Lock()
                self._key_locks[key] = lk
            return lk

    def generation_dir(self, recipe: FixtureRecipe) -> Path:
        return self.store_root / f"{recipe.name}-{recipe.key()}"

    def ensure_published(
        self,
        recipe: FixtureRecipe,
        builder: Callable[[Path], None],
        *,
        allow_reuse: bool = True,
    ) -> Path:
        key = recipe.key()
        gen_dir = self.generation_dir(recipe)
        manifest_path = gen_dir / ".agni-fixture-manifest.json"
        payload_dir = gen_dir / "payload"

        with self._lock_for_key(key):
            if allow_reuse and manifest_path.is_file() and payload_dir.is_dir():
                if self.verify_generation(gen_dir):
                    self.hits += 1
                    return payload_dir
                # Corrupt or tampered generation: rebuild cleanly.
                _set_tree_readonly(gen_dir, False)
                shutil.rmtree(gen_dir, ignore_errors=True)

            staging = self.store_root / f".staging-{recipe.name}-{key}-{os.getpid()}-{time.monotonic_ns()}"
            staging_payload = staging / "payload"
            staging_payload.mkdir(parents=True, exist_ok=False)
            try:
                builder(staging_payload)
                inv = _hash_tree(staging_payload)
                manifest = {
                    "schema": "agni-fixture-manifest/1",
                    "key": key,
                    "name": recipe.name,
                    "producer": recipe.producer,
                    "recipe_version": recipe.recipe_version,
                    "toolchain_digest": recipe.toolchain_digest,
                    "variant": recipe.variant,
                    "files": inv,
                }
                (staging / ".agni-fixture-manifest.json").write_text(
                    json.dumps(manifest, indent=2, sort_keys=True) + "\n",
                    encoding="utf-8",
                )
                if gen_dir.exists():
                    _set_tree_readonly(gen_dir, False)
                    shutil.rmtree(gen_dir, ignore_errors=True)
                os.replace(staging, gen_dir)
                _set_tree_readonly(payload_dir, True)
                self.builds_performed += 1
                return payload_dir
            except Exception:
                _set_tree_readonly(staging, False)
                shutil.rmtree(staging, ignore_errors=True)
                raise

    def verify_generation(self, gen_dir: Path) -> bool:
        manifest_path = gen_dir / ".agni-fixture-manifest.json"
        payload_dir = gen_dir / "payload"
        if not (manifest_path.is_file() and payload_dir.is_dir()):
            return False
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            if manifest.get("schema") != "agni-fixture-manifest/1":
                return False
            actual = _hash_tree(payload_dir)
            return actual == manifest.get("files")
        except (OSError, json.JSONDecodeError, FixtureError):
            return False

    def checkout_mutable_copy(self, recipe: FixtureRecipe, dest: Path) -> Path:
        """Create a verified independent mutable copy (never writable hard links)."""
        gen_dir = self.generation_dir(recipe)
        payload_dir = gen_dir / "payload"
        if not self.verify_generation(gen_dir):
            raise FixtureError(f"fixture {recipe.name} failed integrity verification before copy")
        dest_resolved = Path(dest).resolve()
        if dest_resolved.exists():
            _set_tree_readonly(dest_resolved, False)
            shutil.rmtree(dest_resolved)
        shutil.copytree(payload_dir, dest_resolved, symlinks=False, copy_function=shutil.copy2)
        _set_tree_readonly(dest_resolved, False)
        return dest_resolved

    def acquire_lease(self, key: str) -> None:
        with self._lock:
            self._active_leases[key] = self._active_leases.get(key, 0) + 1

    def release_lease(self, key: str) -> None:
        with self._lock:
            cur = self._active_leases.get(key, 0)
            if cur <= 1:
                self._active_leases.pop(key, None)
            else:
                self._active_leases[key] = cur - 1

    def active_lease_count(self) -> int:
        with self._lock:
            return sum(self._active_leases.values())
