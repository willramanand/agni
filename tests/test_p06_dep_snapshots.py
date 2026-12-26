"""P06 live dependency snapshot DAG, O(1) replace-bit, corruption/warning recovery, and kill-switch tests.

Usage:
    python -I tests/test_p06_dep_snapshots.py <agni_exe> [<work_dir>]
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

EXE_EXT = ".exe" if os.name == "nt" else ""

AGNI_BIN: Path | None = None
WORK_ROOT: Path | None = None
_TEMP_DIR: tempfile.TemporaryDirectory[str] | None = None


def _resolve_config() -> tuple[Path, Path]:
    global AGNI_BIN, WORK_ROOT, _TEMP_DIR
    if AGNI_BIN is not None:
        if WORK_ROOT is None:
            _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p06_dep_snapshots_")
            WORK_ROOT = Path(_TEMP_DIR.name).resolve()
        return AGNI_BIN, WORK_ROOT

    env_bin = os.environ.get("AGNI_BIN")
    if env_bin:
        AGNI_BIN = Path(env_bin).resolve(strict=True)
        if WORK_ROOT is None:
            _TEMP_DIR = tempfile.TemporaryDirectory(prefix="p06_dep_snapshots_")
            WORK_ROOT = Path(_TEMP_DIR.name).resolve()
        return AGNI_BIN, WORK_ROOT
    raise RuntimeError(
        "Provide <agni_exe> [<work_dir>] or set AGNI_BIN environment variable"
    )


def _read_timings(timings_path: Path) -> tuple[dict, dict]:
    if not timings_path.is_file():
        raise AssertionError(f"Missing timings file: {timings_path}")
    detail_path = timings_path.with_name(timings_path.name + ".detail.json")
    if not detail_path.is_file():
        raise AssertionError(f"Missing companion detail timings file: {detail_path}")
    summary = json.loads(timings_path.read_text(encoding="utf-8"))
    detail = json.loads(detail_path.read_text(encoding="utf-8"))
    if summary.get("schema_version") != "0.2":
        raise AssertionError(
            f"Expected summary schema_version == '0.2', got {summary.get('schema_version')!r}"
        )
    if "snapshots" in summary:
        raise AssertionError(
            f"Schema '0.2' summary must not contain 'snapshots': keys={sorted(summary.keys())}"
        )
    if detail.get("schema_version") != "0.2-detail":
        raise AssertionError(
            f"Expected detail schema_version == '0.2-detail', got {detail.get('schema_version')!r}"
        )
    if not isinstance(detail.get("snapshots"), dict):
        raise AssertionError(
            f"Detail '0.2-detail' missing 'snapshots' object: keys={sorted(detail.keys())}"
        )
    return summary, detail


def _snapshots_stats(detail: dict) -> dict:
    stats = detail.get("snapshots")
    if isinstance(stats, dict):
        return stats
    raise AssertionError(
        f"0.2-detail missing snapshots object: keys={sorted(detail.keys())} snapshots={stats!r}"
    )


def _normalize_stdio(text: str) -> str:
    return text.replace("\r\n", "\n")


def _write_pkg(
    ws: Path,
    name: str,
    lib_source: str,
    deps: dict[str, str] | None = None,
    *,
    is_app: bool = False,
) -> tuple[Path, Path, Path]:
    pkg_dir = ws / name
    src_dir = pkg_dir / "src"
    src_dir.mkdir(parents=True, exist_ok=True)
    toml_lines = [
        "[package]",
        f'name = "{name}"',
        'version = "0.1.0"',
    ]
    if deps:
        toml_lines.append("")
        toml_lines.append("[dependencies]")
        for dep_name, rel_path in deps.items():
            toml_lines.append(f'{dep_name} = {{ path = "{rel_path}" }}')
    manifest = pkg_dir / "agni.toml"
    manifest.write_text("\n".join(toml_lines) + "\n", encoding="utf-8")
    entry = src_dir / ("main.agni" if is_app else "lib.agni")
    entry.write_text(lib_source, encoding="utf-8")
    return pkg_dir, manifest, entry


def _decode_pkg_snapshot_id(path: Path) -> str:
    data = path.read_bytes()
    header_bytes = 48
    if len(data) <= header_bytes or not data.startswith(b"AGPK01\x00\x00"):
        return ""
    pos = header_bytes
    length = 0
    shift = 0
    while pos < len(data):
        byte = data[pos]
        pos += 1
        length |= (byte & 0x7F) << shift
        if (byte & 0x80) == 0:
            break
        shift += 7
        if shift > 28:
            return ""
    if pos + length > len(data):
        return ""
    return data[pos : pos + length].decode("utf-8", errors="replace")


def _find_pkg_snapshots(pkg_cache_dir: Path) -> list[Path]:
    if not pkg_cache_dir.is_dir():
        return []
    return sorted(p for p in pkg_cache_dir.glob("*.agnipkgmod") if p.is_file())


def _find_snapshot_for_pkg(pkg_cache_dir: Path, pkg_name: str) -> Path:
    marker = f"_{pkg_name}_pkg_marker".encode("utf-8")
    matches: list[Path] = []
    for path in _find_pkg_snapshots(pkg_cache_dir):
        pkg_id = _decode_pkg_snapshot_id(path)
        norm = pkg_id.replace("\\", "/")
        if (
            pkg_id == pkg_name
            or pkg_id.startswith(f"{pkg_name}-")
            or pkg_id.startswith(f"{pkg_name}@")
            or pkg_name in norm.split("/")
            or marker in path.read_bytes()
        ):
            matches.append(path)
    if len(matches) != 1:
        ids = [(p.name, _decode_pkg_snapshot_id(p)) for p in _find_pkg_snapshots(pkg_cache_dir)]
        raise AssertionError(
            f"Expected exactly 1 snapshot for {pkg_name!r} in {pkg_cache_dir}, got {matches}; all={ids}"
        )
    return matches[0]


def _write_diamond_workspace(ws: Path) -> tuple[Path, Path, Path, Path, Path]:
    _write_pkg(
        ws,
        "core",
        "module core;\n"
        "pub struct Packet: Copy { pub value: i32; }\n"
        "fn _core_pkg_marker(): i32 { return 7; }\n"
        "pub fn base(x: i32): i32 {\n"
        "    return x + _core_pkg_marker();\n"
        "}\n"
        "pub fn make_packet(x: i32): Packet {\n"
        "    return Packet { value: x + 3 };\n"
        "}\n",
    )
    _write_pkg(
        ws,
        "left",
        "module left;\n"
        "import core;\n"
        "pub fn compute_left(x: i32): i32 {\n"
        "    let p = core::make_packet(x);\n"
        "    return core::base(p.value) + 10;\n"
        "}\n",
        {"core": "../core"},
    )
    _write_pkg(
        ws,
        "right",
        "module right;\n"
        "import core;\n"
        "pub fn compute_right(x: i32): i32 {\n"
        "    let p = core::make_packet(x);\n"
        "    return core::base(p.value) + 20;\n"
        "}\n",
        {"core": "../core"},
    )
    app_dir, manifest, main = _write_pkg(
        ws,
        "app",
        "module main;\n"
        "import left;\n"
        "import right;\n"
        "fn main(): i32 {\n"
        "    return (left::compute_left(2) + right::compute_right(3)) % 256;\n"
        "}\n",
        {"left": "../left", "right": "../right"},
        is_app=True,
    )
    pkg_cache_dir = app_dir / ".agni" / "compiler" / "packages"
    core_lib = ws / "core" / "src" / "lib.agni"
    return app_dir, manifest, main, core_lib, pkg_cache_dir


class DependencySnapshotsLiveTests(unittest.TestCase):
    agni: Path
    work_root: Path
    case_dir: Path
    std_cache: Path
    _seq: int = 0

    @classmethod
    def setUpClass(cls) -> None:
        cls.agni, cls.work_root = _resolve_config()

    def setUp(self) -> None:
        self.case_dir = self.work_root / self._testMethodName
        if self.case_dir.exists():
            shutil.rmtree(self.case_dir)
        self.case_dir.mkdir(parents=True)
        self.std_cache = self.case_dir / "std-cache"
        self.std_cache.mkdir()
        self._seq = 0

    def _make_env(self, extra: dict[str, str] | None = None) -> dict[str, str]:
        env = os.environ.copy()
        for key in (
            "AGNI_DAEMON",
            "CRUX_DAEMON",
            "AGNI_NO_INCREMENTAL",
            "AGNI_INTERNAL_CHECK_CACHE",
            "AGNI_PKG_SNAPSHOT",
            "AGNI_STD_SNAPSHOT",
        ):
            env.pop(key, None)
        env["AGNI_DAEMON"] = "off"
        env["AGNI_STD_CACHE"] = str(self.std_cache)
        env["AGNI_INTERNAL_TIMINGS_DETAIL"] = "1"
        if extra:
            env.update(extra)
        return env

    def _next_timings(self, tag: str) -> Path:
        self._seq += 1
        tdir = self.case_dir / "timings"
        tdir.mkdir(exist_ok=True)
        return tdir / f"{self._seq:02d}_{tag}.json"

    def _run_cmd(
        self,
        args: list[str],
        cwd: Path,
        extra_env: dict[str, str] | None = None,
        timeout: int = 180,
    ) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(self.agni), *args],
            cwd=str(cwd),
            env=self._make_env(extra_env),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=False,
            timeout=timeout,
        )

    def _fetch(self, manifest: Path, app_dir: Path) -> None:
        proc = self._run_cmd(
            ["fetch", "--manifest-path", str(manifest), "--offline"], cwd=app_dir
        )
        self.assertEqual(
            proc.returncode,
            0,
            f"fetch failed:\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
        )

    def _run_check(
        self,
        manifest: Path,
        app_dir: Path,
        tag: str,
        *,
        extra_args: list[str] | None = None,
        extra_env: dict[str, str] | None = None,
    ) -> tuple[subprocess.CompletedProcess[str], dict, dict]:
        timings_path = self._next_timings(tag)
        args = [
            "check",
            "--manifest-path",
            str(manifest),
            "--offline",
            "--no-daemon",
            "--timings",
            str(timings_path),
        ]
        if extra_args:
            args.extend(extra_args)
        proc = self._run_cmd(args, cwd=app_dir, extra_env=extra_env)
        summary, detail = _read_timings(timings_path)
        return proc, summary, detail

    def _build_and_run(
        self,
        manifest: Path,
        app_dir: Path,
        tag: str,
        *,
        optimize: bool = False,
        no_incremental: bool = False,
        extra_env: dict[str, str] | None = None,
    ) -> tuple[dict, dict, int, str]:
        out_exe = self.case_dir / f"{self._seq + 1:02d}_{tag}{EXE_EXT}"
        timings_path = self._next_timings(tag)
        args = [
            "build",
            "--manifest-path",
            str(manifest),
            "--offline",
            "--no-daemon",
            "--debug=none",
            "-o",
            str(out_exe),
            "--timings",
            str(timings_path),
        ]
        if optimize:
            args.append("--release")
        if no_incremental:
            args.append("--no-incremental")
        proc = self._run_cmd(args, cwd=app_dir, extra_env=extra_env)
        self.assertEqual(
            proc.returncode,
            0,
            f"{tag} build failed:\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
        )
        summary, detail = _read_timings(timings_path)
        run = subprocess.run(
            [str(out_exe)],
            cwd=str(app_dir),
            env=self._make_env(),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=30,
            check=False,
        )
        return summary, detail, run.returncode, _normalize_stdio(run.stdout)

    def _assert_check_parity(
        self,
        actual: subprocess.CompletedProcess[str],
        oracle: subprocess.CompletedProcess[str],
        label: str,
    ) -> None:
        self.assertEqual(
            actual.returncode,
            oracle.returncode,
            f"{label}: exit mismatch actual={actual.returncode} oracle={oracle.returncode}\n"
            f"actual stderr:\n{actual.stderr}\noracle stderr:\n{oracle.stderr}",
        )
        actual_out = _normalize_stdio(actual.stdout)
        oracle_out = _normalize_stdio(oracle.stdout)
        if actual_out.startswith("{") and oracle_out.startswith("{"):
            actual_doc = json.loads(actual_out)
            oracle_doc = json.loads(oracle_out)
            for doc in (actual_doc, oracle_doc):
                if isinstance(doc, dict):
                    doc.pop("phases", None)
                    doc.pop("elapsed_ms", None)
                    doc.pop("duration_ms", None)
                    doc.pop("total_ms", None)
            self.assertEqual(actual_doc, oracle_doc, f"{label}: JSON mismatch")
        else:
            self.assertEqual(actual_out, oracle_out, f"{label}: stdout mismatch")
        self.assertEqual(
            _normalize_stdio(actual.stderr),
            _normalize_stdio(oracle.stderr),
            f"{label}: stderr mismatch",
        )

    def test_diamond_graph_warm_hydration_and_o1_replace_bit(self) -> None:
        ws = self.case_dir / "diamond"
        app_dir, manifest, main, _, _ = _write_diamond_workspace(ws)
        self._fetch(manifest, app_dir)

        cold_p, _, cold_d = self._run_check(manifest, app_dir, "diamond_cold")
        self.assertEqual(cold_p.returncode, 0, cold_p.stdout + cold_p.stderr)
        cold_snaps = _snapshots_stats(cold_d)
        self.assertEqual(cold_snaps["outcomes"]["published_pkg"], 3, f"cold={cold_snaps}")
        self.assertEqual(cold_snaps["dag_levels"], 2, f"cold={cold_snaps}")
        self.assertEqual(cold_snaps["dag_packages"], 3, f"cold={cold_snaps}")

        # Edit app/src/main.agni to miss P02 check cache and force package snapshot load.
        main.write_text(
            main.read_text(encoding="utf-8").replace("compute_left(2)", "compute_left(4)"),
            encoding="utf-8",
        )
        warm_p, warm_s, warm_d = self._run_check(manifest, app_dir, "diamond_warm")
        self.assertEqual(warm_p.returncode, 0, warm_p.stdout + warm_p.stderr)
        warm_snaps = _snapshots_stats(warm_d)
        self.assertEqual(
            warm_s["counters"]["pkg_snapshot_hits"], 3, f"counters={warm_s['counters']}"
        )
        self.assertGreaterEqual(
            warm_s["counters"]["pkg_snapshot_hydrated_modules"],
            3,
            f"counters={warm_s['counters']}",
        )
        self.assertEqual(
            warm_snaps["replace_bit_ast_decodes_avoided"], 3, f"warm={warm_snaps}"
        )
        self.assertEqual(
            warm_snaps["outcomes"]["accepted_pkg"], 3, f"warm={warm_snaps}"
        )
        oracle_p, _, _ = self._run_check(
            manifest, app_dir, "diamond_oracle", extra_args=["--no-incremental"]
        )
        self._assert_check_parity(warm_p, oracle_p, "diamond warm check vs oracle")

        # Verify O0 and -O (O2) builds match clean --no-incremental oracle.
        for label, opt in (("o0", False), ("o2", True)):
            _, _, exit_inc, out_inc = self._build_and_run(
                manifest, app_dir, f"diamond_{label}_inc", optimize=opt
            )
            _, _, exit_oracle, out_oracle = self._build_and_run(
                manifest,
                app_dir,
                f"diamond_{label}_oracle",
                optimize=opt,
                no_incremental=True,
            )
            self.assertEqual(exit_inc, exit_oracle, f"diamond {label} exit mismatch")
            self.assertEqual(out_inc, out_oracle, f"diamond {label} stdout mismatch")

    def test_chain_and_star_private_leaf_and_layout_edits(self) -> None:
        # Sub-case 1: Chain app -> p3 -> p2 -> p1
        chain_ws = self.case_dir / "chain"
        _, _, p1_lib = _write_pkg(
            chain_ws,
            "p1",
            "module p1;\n"
            "pub struct Node: Copy { pub a: i32; }\n"
            "pub fn leaf(x: i32): i32 {\n"
            "    return x + 5;\n"
            "}\n"
            "pub fn make(x: i32): Node {\n"
            "    return Node { a: leaf(x) };\n"
            "}\n",
        )
        _write_pkg(
            chain_ws,
            "p2",
            "module p2;\n"
            "import p1;\n"
            "pub fn step2(x: i32): i32 {\n"
            "    let n = p1::make(x);\n"
            "    return n.a + 1;\n"
            "}\n",
            {"p1": "../p1"},
        )
        _write_pkg(
            chain_ws,
            "p3",
            "module p3;\n"
            "import p2;\n"
            "pub fn step3(x: i32): i32 {\n"
            "    return p2::step2(x) + 2;\n"
            "}\n",
            {"p2": "../p2"},
        )
        chain_app, chain_manifest, chain_main = _write_pkg(
            chain_ws,
            "app",
            "module main;\n"
            "import p3;\n"
            "fn main(): i32 {\n"
            "    return p3::step3(3) % 256;\n"
            "}\n",
            {"p3": "../p3"},
            is_app=True,
        )
        self._fetch(chain_manifest, chain_app)

        c_cold_p, _, c_cold_d = self._run_check(chain_manifest, chain_app, "chain_cold")
        self.assertEqual(c_cold_p.returncode, 0, c_cold_p.stdout + c_cold_p.stderr)
        c_cold_snaps = _snapshots_stats(c_cold_d)
        self.assertEqual(c_cold_snaps["dag_levels"], 3, f"chain_cold={c_cold_snaps}")
        self.assertEqual(c_cold_snaps["dag_packages"], 3, f"chain_cold={c_cold_snaps}")
        self.assertEqual(
            c_cold_snaps["outcomes"]["published_pkg"], 3, f"chain_cold={c_cold_snaps}"
        )

        # Warm hit on app edit.
        chain_main.write_text(
            chain_main.read_text(encoding="utf-8").replace("step3(3)", "step3(6)"),
            encoding="utf-8",
        )
        c_warm_p, c_warm_s, c_warm_d = self._run_check(
            chain_manifest, chain_app, "chain_warm"
        )
        self.assertEqual(c_warm_p.returncode, 0, c_warm_p.stdout + c_warm_p.stderr)
        self.assertEqual(c_warm_s["counters"]["pkg_snapshot_hits"], 3)
        self.assertEqual(_snapshots_stats(c_warm_d)["replace_bit_ast_decodes_avoided"], 3)

        # Private edit in leaf p1 changes return value.
        p1_lib.write_text(
            p1_lib.read_text(encoding="utf-8").replace("return x + 5;", "return x + 13;"),
            encoding="utf-8",
        )
        c_priv_p, _, c_priv_d = self._run_check(
            chain_manifest, chain_app, "chain_priv_edit"
        )
        self.assertEqual(c_priv_p.returncode, 0, c_priv_p.stdout + c_priv_p.stderr)
        self.assertGreaterEqual(
            _snapshots_stats(c_priv_d)["outcomes"]["source_mismatch"],
            1,
            f"chain_priv={_snapshots_stats(c_priv_d)}",
        )
        c_priv_o, _, _ = self._run_check(
            chain_manifest,
            chain_app,
            "chain_priv_oracle",
            extra_args=["--no-incremental"],
        )
        self._assert_check_parity(c_priv_p, c_priv_o, "chain private edit check")
        _, _, priv_exit_inc, _ = self._build_and_run(
            chain_manifest, chain_app, "chain_priv_build_inc"
        )
        _, _, priv_exit_o, _ = self._build_and_run(
            chain_manifest, chain_app, "chain_priv_build_oracle", no_incremental=True
        )
        self.assertEqual(priv_exit_inc, priv_exit_o)
        self.assertEqual(priv_exit_inc, (6 + 13 + 1 + 2) % 256)

        # Exported struct layout edit in p1 shifts field offset of `a`.
        p1_lib.write_text(
            "module p1;\n"
            "pub struct Node: Copy { pub b: i32; pub a: i32; }\n"
            "pub fn leaf(x: i32): i32 {\n"
            "    return x + 13;\n"
            "}\n"
            "pub fn make(x: i32): Node {\n"
            "    return Node { b: 9, a: leaf(x) };\n"
            "}\n",
            encoding="utf-8",
        )
        c_lay_p, _, c_lay_d = self._run_check(
            chain_manifest, chain_app, "chain_layout_edit"
        )
        self.assertEqual(c_lay_p.returncode, 0, c_lay_p.stdout + c_lay_p.stderr)
        self.assertGreaterEqual(
            _snapshots_stats(c_lay_d)["outcomes"]["source_mismatch"],
            1,
            f"chain_layout={_snapshots_stats(c_lay_d)}",
        )
        _, _, lay_exit_inc, _ = self._build_and_run(
            chain_manifest, chain_app, "chain_layout_build_inc"
        )
        _, _, lay_exit_o, _ = self._build_and_run(
            chain_manifest, chain_app, "chain_layout_build_oracle", no_incremental=True
        )
        self.assertEqual(lay_exit_inc, lay_exit_o)
        self.assertEqual(lay_exit_inc, (6 + 13 + 1 + 2) % 256)

        # Sub-case 2: Star app -> {d1, d2, d3, d4}
        star_ws = self.case_dir / "star"
        deps: dict[str, str] = {}
        imports: list[str] = []
        terms: list[str] = []
        for idx in range(1, 5):
            name = f"d{idx}"
            _write_pkg(
                star_ws,
                name,
                f"module {name};\npub fn val_{idx}(x: i32): i32 {{ return x + {idx}; }}\n",
            )
            deps[name] = f"../{name}"
            imports.append(f"import {name};")
            terms.append(f"{name}::val_{idx}(2)")
        star_app, star_manifest, star_main = _write_pkg(
            star_ws,
            "app",
            "module main;\n"
            + "\n".join(imports)
            + f"\nfn main(): i32 {{ return ({' + '.join(terms)}) % 256; }}\n",
            deps,
            is_app=True,
        )
        self._fetch(star_manifest, star_app)

        s_cold_p, _, s_cold_d = self._run_check(star_manifest, star_app, "star_cold")
        self.assertEqual(s_cold_p.returncode, 0, s_cold_p.stdout + s_cold_p.stderr)
        s_cold_snaps = _snapshots_stats(s_cold_d)
        self.assertEqual(s_cold_snaps["dag_levels"], 1, f"star_cold={s_cold_snaps}")
        self.assertEqual(s_cold_snaps["dag_packages"], 4, f"star_cold={s_cold_snaps}")
        self.assertEqual(
            s_cold_snaps["outcomes"]["published_pkg"], 4, f"star_cold={s_cold_snaps}"
        )

        star_main.write_text(
            star_main.read_text(encoding="utf-8").replace("val_1(2)", "val_1(5)"),
            encoding="utf-8",
        )
        s_warm_p, s_warm_s, s_warm_d = self._run_check(
            star_manifest, star_app, "star_warm"
        )
        self.assertEqual(s_warm_p.returncode, 0, s_warm_p.stdout + s_warm_p.stderr)
        self.assertEqual(s_warm_s["counters"]["pkg_snapshot_hits"], 4)
        self.assertEqual(_snapshots_stats(s_warm_d)["replace_bit_ast_decodes_avoided"], 4)
        s_oracle_p, _, _ = self._run_check(
            star_manifest, star_app, "star_oracle", extra_args=["--no-incremental"]
        )
        self._assert_check_parity(s_warm_p, s_oracle_p, "star warm check vs oracle")

    def test_corrupt_snapshot_and_warning_package_recovery(self) -> None:
        ws = self.case_dir / "corrupt_warn"
        app_dir, manifest, main, core_lib, pkg_cache_dir = _write_diamond_workspace(ws)
        self._fetch(manifest, app_dir)

        cold_p, _, cold_d = self._run_check(manifest, app_dir, "prime")
        self.assertEqual(cold_p.returncode, 0, cold_p.stdout + cold_p.stderr)
        self.assertEqual(_snapshots_stats(cold_d)["outcomes"]["published_pkg"], 3)

        # Corrupt core's .agnipkgmod on disk and force package snapshot load via main edit.
        core_snap = _find_snapshot_for_pkg(pkg_cache_dir, "core")
        raw = bytearray(core_snap.read_bytes())
        raw[len(raw) // 2] ^= 0xFF
        core_snap.write_bytes(bytes(raw))

        main.write_text(
            main.read_text(encoding="utf-8").replace("compute_left(2)", "compute_left(5)"),
            encoding="utf-8",
        )
        rec_p, _, rec_d = self._run_check(manifest, app_dir, "corrupt_recovery")
        self.assertEqual(rec_p.returncode, 0, rec_p.stdout + rec_p.stderr)
        rec_snaps = _snapshots_stats(rec_d)
        self.assertGreaterEqual(
            rec_snaps["outcomes"]["deserialization_error"], 1, f"rec={rec_snaps}"
        )
        rec_o, _, _ = self._run_check(
            manifest, app_dir, "corrupt_oracle", extra_args=["--no-incremental"]
        )
        self._assert_check_parity(rec_p, rec_o, "corrupt snapshot recovery vs oracle")

        # Self-heal: next main edit hits all 3 snapshots cleanly with 0 deserialization errors.
        main.write_text(
            main.read_text(encoding="utf-8").replace("compute_left(5)", "compute_left(6)"),
            encoding="utf-8",
        )
        heal_p, heal_s, heal_d = self._run_check(manifest, app_dir, "after_self_heal")
        self.assertEqual(heal_p.returncode, 0, heal_p.stdout + heal_p.stderr)
        self.assertEqual(heal_s["counters"]["pkg_snapshot_hits"], 3)
        self.assertEqual(
            _snapshots_stats(heal_d)["outcomes"]["deserialization_error"], 0
        )

        # Truncated .agnipkgmod graceful fallback and self-heal.
        core_snap = _find_snapshot_for_pkg(pkg_cache_dir, "core")
        core_snap.write_bytes(core_snap.read_bytes()[:24])
        main.write_text(
            main.read_text(encoding="utf-8").replace("compute_left(6)", "compute_left(9)"),
            encoding="utf-8",
        )
        trunc_p, _, trunc_d = self._run_check(manifest, app_dir, "truncated_recovery")
        self.assertEqual(trunc_p.returncode, 0, trunc_p.stdout + trunc_p.stderr)
        trunc_snaps = _snapshots_stats(trunc_d)
        self.assertGreaterEqual(
            trunc_snaps["outcomes"]["deserialization_error"], 1, f"trunc={trunc_snaps}"
        )
        trunc_o, _, _ = self._run_check(
            manifest, app_dir, "truncated_oracle", extra_args=["--no-incremental"]
        )
        self._assert_check_parity(trunc_p, trunc_o, "truncated snapshot recovery vs oracle")

        # Warning package: clear snapshots so we assert warning package is NOT published.
        for snap_file in _find_pkg_snapshots(pkg_cache_dir):
            snap_file.unlink()
        core_lib.write_text(
            "module core;\n"
            "pub struct Packet: Copy { pub value: i32; }\n"
            '@deprecated("use newer")\n'
            "fn old_helper(): i32 {\n"
            "    return 0;\n"
            "}\n"
            "pub fn base(x: i32): i32 {\n"
            "    return x + 7 + old_helper();\n"
            "}\n"
            "pub fn make_packet(x: i32): Packet {\n"
            "    return Packet { value: x + 3 };\n"
            "}\n",
            encoding="utf-8",
        )
        warn_p, _, warn_d = self._run_check(
            manifest, app_dir, "warning_pkg", extra_args=["--json"]
        )
        self.assertEqual(warn_p.returncode, 0, warn_p.stdout + warn_p.stderr)
        warn_snaps = _snapshots_stats(warn_d)
        self.assertGreaterEqual(
            warn_snaps["outcomes"]["warnings"], 1, f"warn={warn_snaps}"
        )
        self.assertEqual(
            warn_snaps["outcomes"]["published_pkg"], 0, f"warn={warn_snaps}"
        )
        self.assertEqual(
            _find_pkg_snapshots(pkg_cache_dir),
            [],
            "warning dependency must not publish .agnipkgmod",
        )
        warn_o, _, _ = self._run_check(
            manifest,
            app_dir,
            "warning_pkg_oracle",
            extra_args=["--json", "--no-incremental"],
        )
        self._assert_check_parity(warn_p, warn_o, "warning package check vs oracle")

    def test_independent_pkg_and_std_snapshot_kill_switches(self) -> None:
        ws = self.case_dir / "switches"
        app_dir, manifest, main, core_lib, _ = _write_diamond_workspace(ws)
        core_lib.write_text(
            "module core;\n"
            "import std::uuid::Uuid;\n"
            "pub struct Packet: Copy { pub value: i32; }\n"
            "fn _core_pkg_marker(): i32 {\n"
            "    let u = Uuid::nil();\n"
            "    return if (u.is_nil()) { 7 } else { 8 };\n"
            "}\n"
            "pub fn base(x: i32): i32 {\n"
            "    return x + _core_pkg_marker();\n"
            "}\n"
            "pub fn make_packet(x: i32): Packet {\n"
            "    return Packet { value: x + 3 };\n"
            "}\n",
            encoding="utf-8",
        )
        self._fetch(manifest, app_dir)

        cold_p, _, cold_d = self._run_check(manifest, app_dir, "prime")
        self.assertEqual(cold_p.returncode, 0, cold_p.stdout + cold_p.stderr)
        self.assertEqual(_snapshots_stats(cold_d)["outcomes"]["published_pkg"], 3)

        # AGNI_PKG_SNAPSHOT=off disables package snapshots while std snapshot still hits.
        main.write_text(
            main.read_text(encoding="utf-8").replace("compute_left(2)", "compute_left(7)"),
            encoding="utf-8",
        )
        pkg_off_p, pkg_off_s, pkg_off_d = self._run_check(
            manifest,
            app_dir,
            "pkg_snapshot_off",
            extra_env={"AGNI_PKG_SNAPSHOT": "off"},
        )
        self.assertEqual(pkg_off_p.returncode, 0, pkg_off_p.stdout + pkg_off_p.stderr)
        pkg_off_snaps = _snapshots_stats(pkg_off_d)
        self.assertEqual(pkg_off_s["counters"]["pkg_snapshot_hits"], 0)
        self.assertEqual(
            pkg_off_s["counters"]["std_snapshot_hit"],
            1,
            f"std snapshot must still hit when only AGNI_PKG_SNAPSHOT=off: {pkg_off_s['counters']}",
        )
        self.assertGreaterEqual(
            pkg_off_snaps["outcomes"]["disabled"], 1, f"pkg_off={pkg_off_snaps}"
        )
        oracle_p, _, _ = self._run_check(
            manifest, app_dir, "switches_oracle_1", extra_args=["--no-incremental"]
        )
        self._assert_check_parity(pkg_off_p, oracle_p, "AGNI_PKG_SNAPSHOT=off vs oracle")

        # AGNI_STD_SNAPSHOT=off disables std snapshot while package snapshots still hit.
        main.write_text(
            main.read_text(encoding="utf-8").replace("compute_left(7)", "compute_left(8)"),
            encoding="utf-8",
        )
        std_off_p, std_off_s, std_off_d = self._run_check(
            manifest,
            app_dir,
            "std_snapshot_off",
            extra_env={"AGNI_STD_SNAPSHOT": "off"},
        )
        self.assertEqual(std_off_p.returncode, 0, std_off_p.stdout + std_off_p.stderr)
        std_off_snaps = _snapshots_stats(std_off_d)
        self.assertEqual(std_off_s["counters"]["std_snapshot_hit"], 0)
        self.assertEqual(
            std_off_s["counters"]["pkg_snapshot_hits"],
            3,
            f"pkg snapshots must still hit when only AGNI_STD_SNAPSHOT=off: {std_off_s['counters']}",
        )
        self.assertGreaterEqual(
            std_off_snaps["outcomes"]["disabled"], 1, f"std_off={std_off_snaps}"
        )
        oracle_p2, _, _ = self._run_check(
            manifest, app_dir, "switches_oracle_2", extra_args=["--no-incremental"]
        )
        self._assert_check_parity(std_off_p, oracle_p2, "AGNI_STD_SNAPSHOT=off vs oracle")


def _parse_cli_args() -> list[str]:
    global AGNI_BIN, WORK_ROOT
    args = sys.argv[1:]
    if args and not args[0].startswith("-") and Path(args[0]).is_file():
        AGNI_BIN = Path(args[0]).resolve(strict=True)
        args = args[1:]
        if args and not args[0].startswith("-"):
            WORK_ROOT = Path(args[0]).resolve()
            WORK_ROOT.mkdir(parents=True, exist_ok=True)
            args = args[1:]
    return [sys.argv[0], *args]


if __name__ == "__main__":
    unittest.main(argv=_parse_cli_args())
