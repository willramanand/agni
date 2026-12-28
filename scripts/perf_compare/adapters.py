"""Tool adapters for Agni, Blood, Rattle, Rust, and C++ with honest capability disclosure."""

from __future__ import annotations

from dataclasses import dataclass, field
import os
from pathlib import Path
import shutil
import sys
from typing import Any

from .config import build_allowlisted_env, sha256_file
from .process import ProcessResult, run_process


@dataclass
class ProbeReport:
    tool: str
    status: str  # "available" | "unavailable"
    reason: str
    binary: str | None
    revision: str
    capabilities: dict[str, Any] = field(default_factory=dict)

    def to_dict(self) -> dict[str, Any]:
        return {
            "tool": self.tool,
            "status": self.status,
            "reason": self.reason,
            "binary": self.binary,
            "revision": self.revision,
            "capabilities": self.capabilities,
        }


class ToolAdapter:
    name: str = "base"

    def probe(self) -> ProbeReport:
        raise NotImplementedError

    def prepare(self, workspace: Path) -> None:
        workspace.mkdir(parents=True, exist_ok=True)

    def clean_workspace(self, workspace: Path) -> None:
        for sub in (".agni", "target", "build-ninja"):
            p = workspace / sub
            if p.exists():
                shutil.rmtree(p, ignore_errors=True)

    def check(self, workspace: Path, *, profile: str = "dev", daemon: bool = False, extra_args: list[str] | None = None) -> ProcessResult:
        raise NotImplementedError

    def build(self, workspace: Path, *, profile: str = "dev", daemon: bool = False, extra_args: list[str] | None = None) -> tuple[ProcessResult, Path | None]:
        raise NotImplementedError

    def run(self, executable: Path, cwd: Path, *, timeout_s: float = 60.0) -> ProcessResult:
        return run_process([str(executable)], cwd=cwd, env=build_allowlisted_env(), timeout_s=timeout_s)

    def apply_edit(self, target_file: Path, old_text: str, new_text: str) -> None:
        body = target_file.read_text(encoding="utf-8")
        if old_text not in body:
            raise ValueError(f"edit anchor not found in {target_file}")
        target_file.write_text(body.replace(old_text, new_text, 1), encoding="utf-8")

    def restore(self, target_file: Path, original_bytes: bytes) -> None:
        target_file.write_bytes(original_bytes)

    def collect(self, res: ProcessResult) -> dict[str, Any]:
        return {
            "argv": list(res.argv),
            "returncode": res.returncode,
            "wall_ns": res.wall_ns,
            "cpu_ns": res.cpu_ns,
            "peak_rss_bytes": res.peak_rss_bytes,
            "timed_out": res.timed_out,
        }


class AgniAdapter(ToolAdapter):
    name = "agni"

    def __init__(self, binary: Path, *, extra_env: dict[str, str] | None = None) -> None:
        self.binary = Path(binary).resolve()
        self.extra_env = dict(extra_env or {})

    def probe(self) -> ProbeReport:
        if not self.binary.is_file():
            return ProbeReport(self.name, "unavailable", f"missing binary: {self.binary}", None, "missing")
        res = run_process([str(self.binary), "--version"], cwd=self.binary.parent, env=build_allowlisted_env(), timeout_s=15.0)
        if res.returncode != 0:
            return ProbeReport(self.name, "unavailable", f"--version failed ({res.returncode})", str(self.binary), "error")
        ver = (res.stdout.strip() or res.stderr.strip() or "unknown").splitlines()[0]
        digest = sha256_file(self.binary)
        return ProbeReport(
            tool=self.name,
            status="available",
            reason="ok",
            binary=str(self.binary),
            revision=f"{ver}@{digest[:16]}",
            capabilities={
                "sha256": digest,
                "profiles": ["dev-O0", "opt-O1", "release-O2", "release-O3"],
                "daemon": True,
                "safety": "checked",
                "proof_mode": "not-applicable",
            },
        )

    def _env(self, *, daemon: bool, cache_root: Path | None = None) -> dict[str, str]:
        extra = {
            "AGNI_DAEMON": "on" if daemon else "off",
            "AGNI_COLOR": "never",
            "AGNI_DIAGNOSTIC_STYLE": "plain",
            **self.extra_env,
        }
        if cache_root is not None:
            extra["AGNI_CACHE_DIR"] = str(cache_root)
        return build_allowlisted_env(extra)

    def check(self, workspace: Path, *, profile: str = "dev", daemon: bool = False, extra_args: list[str] | None = None) -> ProcessResult:
        cmd = [str(self.binary), "check", "--manifest-path", str(workspace / "agni.toml"), "--offline"]
        if not daemon:
            cmd.append("--no-daemon")
        if profile == "release":
            cmd.append("--release")
        if extra_args:
            cmd.extend(extra_args)
        return run_process(cmd, cwd=workspace, env=self._env(daemon=daemon), timeout_s=180.0)

    def build(self, workspace: Path, *, profile: str = "dev", daemon: bool = False, extra_args: list[str] | None = None) -> tuple[ProcessResult, Path | None]:
        cmd = [str(self.binary), "build", "--manifest-path", str(workspace / "agni.toml"), "--offline", "--debug=none"]
        if not daemon:
            cmd.append("--no-daemon")
        if profile == "release":
            cmd.append("--release")
        if extra_args:
            cmd.extend(extra_args)
        res = run_process(cmd, cwd=workspace, env=self._env(daemon=daemon), timeout_s=300.0)
        ext = ".exe" if sys.platform == "win32" else ""
        subdir = "release" if profile == "release" else "dev"
        cand_dir = workspace / ".agni" / "build" / subdir
        exe: Path | None = None
        if cand_dir.is_dir():
            for p in sorted(cand_dir.iterdir()):
                if p.is_file() and (not ext or p.suffix.lower() == ext):
                    if not p.name.endswith((".pdb", ".lib", ".dll", ".so")):
                        exe = p
                        break
        return res, exe


class RustAdapter(ToolAdapter):
    name = "rust"

    def __init__(self, cargo: str | None = None) -> None:
        self.cargo = cargo or shutil.which("cargo")
        self.rustc = shutil.which("rustc")

    def probe(self) -> ProbeReport:
        if not self.cargo or not self.rustc:
            return ProbeReport(self.name, "unavailable", "cargo or rustc not found on PATH", None, "missing")
        res = run_process([self.rustc, "--version"], cwd=Path.cwd(), env=build_allowlisted_env(), timeout_s=15.0)
        if res.returncode != 0:
            return ProbeReport(self.name, "unavailable", f"rustc --version failed ({res.returncode})", self.rustc, "error")
        return ProbeReport(
            tool=self.name,
            status="available",
            reason="ok",
            binary=self.cargo,
            revision=res.stdout.strip(),
            capabilities={
                "profiles": ["cargo-dev", "cargo-release", "cargo-release-incremental", "rustc-standalone"],
                "safety": "checked-dev-wrapping-release",
                "proof_mode": "not-applicable",
            },
        )

    def check(self, workspace: Path, *, profile: str = "dev", daemon: bool = False, extra_args: list[str] | None = None) -> ProcessResult:
        assert self.cargo
        cmd = [self.cargo, "check", "--offline"]
        if profile == "release":
            cmd.append("--release")
        if extra_args:
            cmd.extend(extra_args)
        return run_process(cmd, cwd=workspace, env=build_allowlisted_env({"CARGO_TARGET_DIR": str(workspace / "target")}), timeout_s=300.0)

    def build(self, workspace: Path, *, profile: str = "dev", daemon: bool = False, extra_args: list[str] | None = None) -> tuple[ProcessResult, Path | None]:
        assert self.cargo
        cmd = [self.cargo, "build", "--offline"]
        if profile == "release":
            cmd.append("--release")
        if extra_args:
            cmd.extend(extra_args)
        env = build_allowlisted_env({"CARGO_TARGET_DIR": str(workspace / "target")})
        res = run_process(cmd, cwd=workspace, env=env, timeout_s=300.0)
        ext = ".exe" if sys.platform == "win32" else ""
        subdir = "release" if profile == "release" else "debug"
        exe_dir = workspace / "target" / subdir
        exe = None
        if exe_dir.is_dir():
            for p in sorted(exe_dir.iterdir()):
                if p.is_file() and p.name.startswith("flat_") and p.suffix.lower() == ext:
                    exe = p
                    break
        return res, exe


class CppAdapter(ToolAdapter):
    name = "cpp"

    def __init__(self, clangxx: str | None = None, ninja: str | None = None) -> None:
        self.clangxx = clangxx or shutil.which("clang++") or (
            r"C:\Program Files\LLVM\bin\clang++.exe" if Path(r"C:\Program Files\LLVM\bin\clang++.exe").is_file() else None
        )
        self.ninja = ninja or shutil.which("ninja")

    def probe(self) -> ProbeReport:
        if not self.clangxx or not self.ninja:
            return ProbeReport(self.name, "unavailable", "clang++ or ninja not found", self.clangxx, "missing")
        res = run_process([self.clangxx, "--version"], cwd=Path.cwd(), env=build_allowlisted_env(), timeout_s=15.0)
        if res.returncode != 0:
            return ProbeReport(self.name, "unavailable", f"clang++ --version failed ({res.returncode})", self.clangxx, "error")
        first = (res.stdout.strip() or "unknown").splitlines()[0]
        return ProbeReport(
            tool=self.name,
            status="available",
            reason="ok",
            binary=self.clangxx,
            revision=first,
            capabilities={
                "ninja": self.ninja,
                "profiles": ["O0", "O2"],
                "safety": "checked-builtins-or-default",
                "proof_mode": "not-applicable",
            },
        )

    def _write_ninja(self, workspace: Path, *, opt: str) -> Path:
        assert self.clangxx
        bld = workspace / "build-ninja"
        bld.mkdir(parents=True, exist_ok=True)
        src_dir = workspace / "src"
        ext = ".exe" if sys.platform == "win32" else ""
        obj_ext = ".obj" if sys.platform == "win32" else ".o"
        cxx = str(Path(self.clangxx)).replace("\\", "/")
        lines = [
            f"cxx = {cxx}",
            f"cxxflags = -std=c++20 -{opt} -MMD -MF $out.d",
            "rule cc",
            "  depfile = $out.d",
            "  deps = gcc",
            "  command = $cxx $cxxflags -c $in -o $out",
            "rule link",
            "  command = $cxx $in -o $out",
        ]
        objs: list[str] = []
        for cpp in sorted(src_dir.glob("*.cpp")):
            obj = f"{cpp.stem}{obj_ext}"
            objs.append(obj)
            in_p = str(cpp.resolve()).replace("\\", "/")
            lines.append(f"build {obj}: cc {in_p}")
        out_bin = f"app{ext}"
        lines.append(f"build {out_bin}: link {' '.join(objs)}")
        lines.append(f"default {out_bin}")
        (bld / "build.ninja").write_text("\n".join(lines) + "\n", encoding="utf-8")
        return bld / out_bin

    def check(self, workspace: Path, *, profile: str = "dev", daemon: bool = False, extra_args: list[str] | None = None) -> ProcessResult:
        assert self.clangxx
        res, _ = self.build(workspace, profile=profile, daemon=daemon, extra_args=extra_args)
        return res

    def build(self, workspace: Path, *, profile: str = "dev", daemon: bool = False, extra_args: list[str] | None = None) -> tuple[ProcessResult, Path | None]:
        assert self.ninja
        opt = "O2" if profile == "release" else "O0"
        out_bin = self._write_ninja(workspace, opt=opt)
        cmd = [self.ninja, "-C", str(workspace / "build-ninja")]
        if extra_args:
            cmd.extend(extra_args)
        res = run_process(cmd, cwd=workspace, env=build_allowlisted_env(), timeout_s=300.0)
        return res, out_bin if out_bin.is_file() else None


class BloodAdapter(ToolAdapter):
    name = "blood"

    def __init__(self, binary: str | None = None) -> None:
        self.binary = binary or shutil.which("blood")

    def probe(self) -> ProbeReport:
        if not self.binary:
            return ProbeReport(
                self.name,
                "unavailable",
                "blood binary not found on PATH (install pinned anomalyco/blood or pass --blood)",
                None,
                "missing",
                capabilities={"supported_lanes": ["check", "build"], "windows_status": "experimental-or-wsl"},
            )
        res = run_process([self.binary, "--version"], cwd=Path.cwd(), env=build_allowlisted_env(), timeout_s=15.0)
        if res.returncode != 0:
            return ProbeReport(self.name, "unavailable", f"blood --version failed ({res.returncode})", self.binary, "error")
        return ProbeReport(
            self.name,
            "available",
            "ok",
            self.binary,
            (res.stdout.strip() or res.stderr.strip()).splitlines()[0],
            capabilities={"supported_lanes": ["check", "build"], "safety": "checked", "proof_mode": "not-applicable"},
        )


class RattleAdapter(ToolAdapter):
    name = "rattle"

    def __init__(self, binary: str | None = None) -> None:
        self.binary = binary or shutil.which("rattle")

    def probe(self) -> ProbeReport:
        if sys.platform != "linux":
            return ProbeReport(
                self.name,
                "unavailable",
                f"rattle requires x86-64 Linux (host os={sys.platform}); run Linux/WSL lane with pinned rattle",
                None,
                "unsupported-host",
                capabilities={"supported_lanes": ["unproved", "proved"], "required_os": "linux-x86_64"},
            )
        if not self.binary:
            return ProbeReport(
                self.name,
                "unavailable",
                "rattle binary not found on PATH (install pinned anthropics/rattle or pass --rattle)",
                None,
                "missing",
                capabilities={"supported_lanes": ["unproved", "proved"], "required_os": "linux-x86_64"},
            )
        res = run_process([self.binary, "--version"], cwd=Path.cwd(), env=build_allowlisted_env(), timeout_s=15.0)
        if res.returncode != 0:
            return ProbeReport(self.name, "unavailable", f"rattle --version failed ({res.returncode})", self.binary, "error")
        return ProbeReport(
            self.name,
            "available",
            "ok",
            self.binary,
            (res.stdout.strip() or res.stderr.strip()).splitlines()[0],
            capabilities={"supported_lanes": ["unproved", "proved"], "safety": "checked-or-proved"},
        )


def probe_all_adapters(*, agni_bin: Path, blood_bin: str | None = None, rattle_bin: str | None = None) -> dict[str, ProbeReport]:
    adapters: list[ToolAdapter] = [
        AgniAdapter(agni_bin),
        BloodAdapter(blood_bin),
        RattleAdapter(rattle_bin),
        RustAdapter(),
        CppAdapter(),
    ]
    return {a.name: a.probe() for a in adapters}
