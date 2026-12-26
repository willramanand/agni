"""L4.9 Part 1: Generalized Per-Package Checked Snapshots (.agnipkgmod) tests.

The CMake-built package snapshot probe checks the following behaviors.
  1. Real Agni multi-module package load -> check -> check_borrows -> async_transform ->
     serialize_package_snapshot -> read_package_snapshot -> hydrate_package_snapshot_units.
  2. Strict field-by-field parity between hydrated Program/Module tables and a fresh check()
     across structs, enums, nominal_layouts, nominal_depths, conformances, associated_types,
     associated_consts, conformance_methods, conformance_homes, struct_interface_methods,
     generic instances, tuples, closure_environments, result_shapes, async fn ops/polls, and
     non_root_body_checks (const_for, generic_edges, static_assert).
  3. Strict security & completeness rejections: wrong secret/package_id/context, bad magic/version/
     flags/MAC, bit-flips, truncations, trailing bytes, oversize, symlink refusal, disk staleness,
     and pre-MAC / post-decode removal or corruption of nominal_layouts, nominal_depths,
     conformances (with orphaned assoc/condition/home), async ops/polls, and partial dep trees
     triggering atomic rollback with zero partial state.
  4. L4.4 SplitSurfaceHash early cutoff vs consumed-facet / replace_bit invalidation on upstream
     package dependencies.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "tests"))
from frontend_probe import stage_probe  # noqa: E402

BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or REPO / "build-release").resolve()
EXE = ".exe" if os.name == "nt" else ""


def fixture_env():
    # CTest uses AGNI_BUILD_DIR to locate the tool. Package output belongs in the fixture.
    env = os.environ.copy()
    env.pop("AGNI_BUILD_DIR", None)
    return env


def run_probe(work: Path) -> str:
    probe_exe = stage_probe(work, BUILD_DIR, "agni-pkg-snapshot-probe")
    probe_work = work / "probe_work"
    run_res = subprocess.run(
        [str(probe_exe), str(probe_work)],
        capture_output=True,
        text=True,
        timeout=120,
    )
    if run_res.returncode != 0:
        raise AssertionError(
            f"pkg_snapshot_probe failed ({run_res.returncode}):\nSTDOUT:\n{run_res.stdout}\nSTDERR:\n{run_res.stderr}"
        )

    # Also test directory junction / symlink refusal directly via read/write_package_snapshot.
    cache_dir = probe_work / "cache"
    linked_dir = work / "linked_cache"
    if os.name == "nt":
        subprocess.run(["cmd", "/d", "/c", "mklink", "/J", str(linked_dir), str(cache_dir)], check=True, capture_output=True)
    else:
        os.symlink(cache_dir, linked_dir, target_is_directory=True)
    try:
        link_res = subprocess.run(
            [str(probe_exe), "--refuse-link", str(linked_dir), str(cache_dir / "pkg_alpha.agnipkgmod")],
            capture_output=True,
            text=True,
            timeout=60,
        )
        if link_res.returncode != 0:
            raise AssertionError(
                f"symlink refusal probe failed ({link_res.returncode}):\nSTDOUT:\n{link_res.stdout}\nSTDERR:\n{link_res.stderr}"
            )
        assert not (cache_dir / "victim.agnipkgmod").exists()
        assert "ok l4_9_symlink_refusal" in link_res.stdout
    finally:
        if os.name == "nt" and linked_dir.exists() and not linked_dir.is_symlink():
            os.rmdir(linked_dir)
        elif linked_dir.is_symlink():
            linked_dir.unlink()

    return run_res.stdout


class L49PackageSnapshotTests(unittest.TestCase):
    def test_package_snapshot_parity_completeness_tamper_and_surface_cutoff(self) -> None:
        with tempfile.TemporaryDirectory(prefix="l4_9_pkg-") as tmp:
            out = run_probe(Path(tmp))
            self.assertIn("ok l4_9_pkg_snapshot", out)

    def test_symlink_refusal_on_pkg_snapshot_read(self) -> None:
        # Verify CLI binary still builds & runs cleanly with L4.9 generalized std_snapshot too.
        agni = BUILD_DIR / f"agni{EXE}"
        self.assertTrue(agni.is_file(), f"missing {agni}")
        with tempfile.TemporaryDirectory(prefix="l4_9_cli-") as tmp:
            root = Path(tmp)
            src = root / "app.agni"
            src.write_text(
                "module app;\nfn main(): i32 { return 0; }\n",
                encoding="utf-8",
            )
            exe = root / f"app{EXE}"
            std_cache = root / "std_cache"
            res = subprocess.run(
                [
                    str(agni),
                    "build",
                    str(src),
                    "-o",
                    str(exe),
                    "--cache-root",
                    str(root / ".agni"),
                ],
                env={**fixture_env(), "AGNI_STD_CACHE": str(std_cache), "AGNI_STD_SNAPSHOT": "on", "AGNI_DAEMON": "0"},
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res.returncode, 0, res.stderr)

    def test_end_to_end_multi_package_dag_early_cutoff_and_timings(self) -> None:
        agni = BUILD_DIR / f"agni{EXE}"
        self.assertTrue(agni.is_file(), f"missing {agni}")

        with tempfile.TemporaryDirectory(prefix="l4_9_e2e-") as tmp:
            ws = Path(tmp)
            dep_dir = ws / "dep"
            mid_dir = ws / "mid"
            app_dir = ws / "app"
            cache_dir = ws / "cache"
            std_cache = ws / "std_cache"
            for d in (dep_dir / "src", mid_dir / "src", app_dir / "src"):
                d.mkdir(parents=True)

            (dep_dir / "agni.toml").write_text(
                '[package]\nname = "dep"\nversion = "0.1.0"\nedition = "2026"\n',
                encoding="utf-8",
            )
            dep_lib = dep_dir / "src" / "lib.agni"
            dep_lib.write_text(
                "module lib;\n\n"
                "pub fn dep_calc(v: i32): i32 {\n"
                "    return v + 10;\n"
                "}\n\n"
                "@codegen::inline pub fn dep_fast(v: i32): i32 {\n"
                "    return v * 2;\n"
                "}\n",
                encoding="utf-8",
            )

            (mid_dir / "agni.toml").write_text(
                '[package]\nname = "mid"\nversion = "0.1.0"\nedition = "2026"\n\n'
                '[dependencies]\ndep = { path = "../dep" }\n',
                encoding="utf-8",
            )
            (mid_dir / "src" / "lib.agni").write_text(
                "module lib;\nimport dep::dep_calc;\n\n"
                "pub fn mid_calc(v: i32): i32 {\n"
                "    return dep_calc(v) + 1;\n"
                "}\n",
                encoding="utf-8",
            )

            (app_dir / "agni.toml").write_text(
                '[package]\nname = "app"\nversion = "0.1.0"\nedition = "2026"\n\n'
                '[dependencies]\nmid = { path = "../mid" }\n',
                encoding="utf-8",
            )
            (app_dir / "src" / "main.agni").write_text(
                "module main;\nimport mid::mid_calc;\n\n"
                "fn main(): i32 {\n"
                "    return mid_calc(5);\n"
                "}\n",
                encoding="utf-8",
            )

            env = {
                **fixture_env(),
                "AGNI_DAEMON": "0",
                "AGNI_INTERNAL_CHECK_CACHE": "off",
                "AGNI_STD_CACHE": str(std_cache),
                "AGNI_STD_SNAPSHOT": "on",
                "AGNI_PKG_SNAPSHOT": "on",
            }

            fetch_res = subprocess.run(
                [str(agni), "fetch", "--manifest-path", str(app_dir / "agni.toml")],
                env=env,
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(
                fetch_res.returncode,
                0,
                f"fetch failed:\n{fetch_res.stdout}\n{fetch_res.stderr}",
            )

            def run_check(step: str) -> dict:
                tim_path = ws / f"timings_{step}.json"
                res = subprocess.run(
                    [
                        str(agni),
                        "check",
                        "--manifest-path",
                        str(app_dir / "agni.toml"),
                        "--offline",
                        "--cache-dir",
                        str(cache_dir),
                        "--timings",
                        str(tim_path),
                    ],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(res.returncode, 0, f"{step} failed:\n{res.stdout}\n{res.stderr}")
                self.assertTrue(tim_path.is_file(), f"missing {tim_path}")
                return json.loads(tim_path.read_text(encoding="utf-8"))["counters"]

            # Backdate initial sources slightly so snapshot stat freshness doesn't race with mtime.
            old_ns = time.time_ns() - 5_000_000_000
            for p in (dep_lib, mid_dir / "src" / "lib.agni", app_dir / "src" / "main.agni"):
                os.utime(p, ns=(old_ns, old_ns))

            # 1. Cold check: misses both dependency packages and writes two .agnipkgmod snapshots.
            c1 = run_check("cold")
            self.assertEqual(c1["pkg_snapshot_misses"], 2, c1)
            self.assertEqual(c1["pkg_snapshot_hits"], 0, c1)
            pkg_mods = list((cache_dir / "packages").glob("*.agnipkgmod"))
            self.assertEqual(len(pkg_mods), 2, pkg_mods)

            # 2. Warm check: hits both dep and mid and hydrates both from `.agnipkgmod`.
            c2 = run_check("warm")
            self.assertEqual(c2["pkg_snapshot_hits"], 2, c2)
            self.assertEqual(c2["pkg_snapshot_misses"], 0, c2)
            self.assertGreaterEqual(c2["pkg_snapshot_hydrated_modules"], 2, c2)

            # 3. Body-only edit in leaf `dep::dep_calc` (non-inline, shifts line numbers too):
            # `dep` misses and re-checks, while `mid` stays HIT via L4.4 early cutoff.
            dep_lib.write_text(
                "module lib;\n\n"
                "pub fn dep_calc(v: i32): i32 {\n"
                "    let shifted = v + 15;\n"
                "    return shifted + 5;\n"
                "}\n\n"
                "@codegen::inline pub fn dep_fast(v: i32): i32 {\n"
                "    return v * 2;\n"
                "}\n",
                encoding="utf-8",
            )
            os.utime(dep_lib, ns=(old_ns + 1_000_000_000, old_ns + 1_000_000_000))
            c3 = run_check("body_cutoff")
            self.assertEqual(c3["pkg_snapshot_misses"], 1, c3)
            self.assertEqual(c3["pkg_snapshot_hits"], 1, c3)
            self.assertGreaterEqual(c3["pkg_snapshot_hydrated_modules"], 1, c3)

            # 4. Edit unused `@codegen::inline` fn in `dep` (`mid` does NOT consume Inline facet):
            # `dep` misses, while `mid` STILL stays HIT.
            dep_lib.write_text(
                "module lib;\n\n"
                "pub fn dep_calc(v: i32): i32 {\n"
                "    let shifted = v + 15;\n"
                "    return shifted + 5;\n"
                "}\n\n"
                "@codegen::inline pub fn dep_fast(v: i32): i32 {\n"
                "    return v * 3 + 1;\n"
                "}\n",
                encoding="utf-8",
            )
            os.utime(dep_lib, ns=(old_ns + 2_000_000_000, old_ns + 2_000_000_000))
            c4 = run_check("unused_inline_cutoff")
            self.assertEqual(c4["pkg_snapshot_misses"], 1, c4)
            self.assertEqual(c4["pkg_snapshot_hits"], 1, c4)

            # 5. Exported interface addition in `dep` changes its Decl facet:
            # BOTH `dep` and `mid` invalidate and miss.
            dep_lib.write_text(
                "module lib;\n\n"
                "pub fn dep_calc(v: i32): i32 {\n"
                "    let shifted = v + 15;\n"
                "    return shifted + 5;\n"
                "}\n\n"
                "@codegen::inline pub fn dep_fast(v: i32): i32 {\n"
                "    return v * 3 + 1;\n"
                "}\n\n"
                "pub fn dep_added(v: i32): i32 {\n"
                "    return v;\n"
                "}\n",
                encoding="utf-8",
            )
            os.utime(dep_lib, ns=(old_ns + 3_000_000_000, old_ns + 3_000_000_000))
            c5 = run_check("iface_invalidate")
            self.assertEqual(c5["pkg_snapshot_misses"], 2, c5)
            self.assertEqual(c5["pkg_snapshot_hits"], 0, c5)

            # 6. Full `agni build` reuses hydrated snapshots cleanly and produces working binary.
            exe_out = ws / f"app_bin{EXE}"
            build_tim = ws / "timings_build.json"
            build_res = subprocess.run(
                [
                    str(agni),
                    "build",
                    "--manifest-path",
                    str(app_dir / "agni.toml"),
                    "--offline",
                    "--cache-dir",
                    str(cache_dir),
                    "--timings",
                    str(build_tim),
                    "-o",
                    str(exe_out),
                ],
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(build_res.returncode, 0, build_res.stderr)
            cb = json.loads(build_tim.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(cb["pkg_snapshot_hits"], 2, cb)
            run_app = subprocess.run([str(exe_out)], capture_output=True, timeout=30)
            self.assertEqual(run_app.returncode, 26)  # mid_calc(5) = (5 + 15 + 5) + 1 = 26

            # 7. Verify direct `agni check` with `--source-plan` + `--timings` hits both `.agnipkgmod`,
            # and verify consumed `@codegen::inline` edit in `dep` DOES invalidate `mid` when used.
            plan_path = ws / "direct_source_plan.toml"
            plan_text = (
                'schema_version = 2\n'
                'entry_package = "p_app"\n'
                'profiles = ["dev"]\n'
                '[[packages]]\n'
                'id = "p_dep"\n'
                f'root = {json.dumps(dep_dir.as_posix())}\n'
                'source_root = "src"\n'
                'entry = "src/lib.agni"\n'
                'name = "dep"\n'
                'version = "0.1.0"\n'
                '[[packages]]\n'
                'id = "p_mid"\n'
                f'root = {json.dumps(mid_dir.as_posix())}\n'
                'source_root = "src"\n'
                'entry = "src/lib.agni"\n'
                'name = "mid"\n'
                'version = "0.1.0"\n'
                '[packages.dependencies]\n'
                'dep = "p_dep"\n'
                '[[packages]]\n'
                'id = "p_app"\n'
                f'root = {json.dumps(app_dir.as_posix())}\n'
                'source_root = "src"\n'
                'entry = "src/main.agni"\n'
                'name = "app"\n'
                'version = "0.1.0"\n'
                '[packages.dependencies]\n'
                'mid = "p_mid"\n'
            )
            plan_path.write_text(plan_text, encoding="utf-8")
            standalone_tim_cold = ws / "timings_standalone_cold.json"
            standalone_cold = subprocess.run(
                [
                    str(agni),
                    "check",
                    str(app_dir / "src" / "main.agni"),
                    "--source-plan",
                    str(plan_path),
                    "--cache-root",
                    str(ws / "standalone_cache"),
                    "--timings",
                    str(standalone_tim_cold),
                ],
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(standalone_cold.returncode, 0, standalone_cold.stderr)
            cc_cold = json.loads(standalone_tim_cold.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(cc_cold["pkg_snapshot_misses"], 2, cc_cold)
            self.assertEqual(cc_cold["pkg_snapshot_hits"], 0, cc_cold)

            standalone_tim = ws / "timings_standalone_warm.json"
            standalone_warm = subprocess.run(
                [
                    str(agni),
                    "check",
                    str(app_dir / "src" / "main.agni"),
                    "--source-plan",
                    str(plan_path),
                    "--cache-root",
                    str(ws / "standalone_cache"),
                    "--timings",
                    str(standalone_tim),
                ],
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(standalone_warm.returncode, 0, standalone_warm.stderr)
            c6 = json.loads(standalone_tim.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(c6["pkg_snapshot_hits"], 2, c6)
            self.assertEqual(c6["pkg_snapshot_misses"], 0, c6)
            self.assertGreaterEqual(c6["pkg_snapshot_hydrated_modules"], 2, c6)

            # Now make `mid` call `dep_fast` (`@codegen::inline`) -> consumes Inline facet.
            (mid_dir / "src" / "lib.agni").write_text(
                "module lib;\nimport dep::dep_calc;\nimport dep::dep_fast;\n\n"
                "pub fn mid_calc(v: i32): i32 {\n"
                "    return dep_calc(v) + dep_fast(v);\n"
                "}\n",
                encoding="utf-8",
            )
            c7 = run_check("mid_uses_inline")
            self.assertEqual(c7["pkg_snapshot_hits"], 1, c7)
            self.assertEqual(c7["pkg_snapshot_misses"], 1, c7)
            dep_lib.write_text(
                "module lib;\n\n"
                "pub fn dep_calc(v: i32): i32 {\n"
                "    let shifted = v + 15;\n"
                "    return shifted + 5;\n"
                "}\n\n"
                "@codegen::inline pub fn dep_fast(v: i32): i32 {\n"
                "    return v * 4;\n"
                "}\n",
                encoding="utf-8",
            )
            os.utime(dep_lib, ns=(old_ns + 4_000_000_000, old_ns + 4_000_000_000))
            c8 = run_check("inline_used_invalidates")
            self.assertEqual(c8["pkg_snapshot_misses"], 2, c8)
            self.assertEqual(c8["pkg_snapshot_hits"], 0, c8)

    def test_field_default_private_generic_and_non_entry_error_caching(self) -> None:
        agni = BUILD_DIR / f"agni{EXE}"
        self.assertTrue(agni.is_file(), f"missing {agni}")

        with tempfile.TemporaryDirectory(prefix="l4_9_reg-") as tmp:
            ws = Path(tmp)
            dep_dir = ws / "dep"
            mid_dir = ws / "mid"
            app_dir = ws / "app"
            cache_dir = ws / "cache"
            std_cache = ws / "std_cache"
            for d in (dep_dir / "src", mid_dir / "src", app_dir / "src"):
                d.mkdir(parents=True)

            (dep_dir / "agni.toml").write_text(
                '[package]\nname = "dep"\nversion = "0.1.0"\nedition = "2026"\n',
                encoding="utf-8",
            )
            dep_lib = dep_dir / "src" / "lib.agni"
            dep_lib.write_text(
                "module lib;\n\n"
                "struct SecretBox {\n"
                "    val: i32;\n"
                "}\n\n"
                "fn priv_scale(v: i32): i32 {\n"
                "    return v + 3;\n"
                "}\n\n"
                "pub struct Config {\n"
                "    pub timeout: i32 = 10;\n"
                "}\n\n"
                "pub fn generic_use<T>(x: T): i32 {\n"
                "    let b = SecretBox { val: priv_scale(4) };\n"
                "    return b.val;\n"
                "}\n",
                encoding="utf-8",
            )
            (mid_dir / "agni.toml").write_text(
                '[package]\nname = "mid"\nversion = "0.1.0"\nedition = "2026"\n\n'
                '[dependencies]\ndep = { path = "../dep" }\n',
                encoding="utf-8",
            )
            (mid_dir / "src" / "lib.agni").write_text(
                "module lib;\nimport dep::Config;\nimport dep::generic_use;\n\n"
                "pub fn run_mid(): i32 {\n"
                "    let c = Config {};\n"
                "    return c.timeout + generic_use<i32>(1);\n"
                "}\n",
                encoding="utf-8",
            )
            (app_dir / "agni.toml").write_text(
                '[package]\nname = "app"\nversion = "0.1.0"\nedition = "2026"\n\n'
                '[dependencies]\nmid = { path = "../mid" }\n',
                encoding="utf-8",
            )
            (app_dir / "src" / "main.agni").write_text(
                "module main;\nimport mid::run_mid;\n\n"
                "fn main(): i32 {\n"
                "    return run_mid();\n"
                "}\n",
                encoding="utf-8",
            )

            env = {
                **fixture_env(),
                "AGNI_DAEMON": "0",
                "AGNI_INTERNAL_CHECK_CACHE": "off",
                "AGNI_STD_CACHE": str(std_cache),
                "AGNI_STD_SNAPSHOT": "on",
                "AGNI_PKG_SNAPSHOT": "on",
            }
            subprocess.run(
                [str(agni), "fetch", "--manifest-path", str(app_dir / "agni.toml")],
                env=env,
                check=True,
                capture_output=True,
                text=True,
                timeout=60,
            )
            old_ns = time.time_ns() - 5_000_000_000
            for p in (dep_lib, mid_dir / "src" / "lib.agni", app_dir / "src" / "main.agni"):
                os.utime(p, ns=(old_ns, old_ns))

            def run_check(step: str) -> dict:
                tim_path = ws / f"reg_{step}.json"
                res = subprocess.run(
                    [
                        str(agni),
                        "check",
                        "--manifest-path",
                        str(app_dir / "agni.toml"),
                        "--offline",
                        "--cache-dir",
                        str(cache_dir),
                        "--timings",
                        str(tim_path),
                    ],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(res.returncode, 0, f"{step} failed:\n{res.stdout}\n{res.stderr}")
                return json.loads(tim_path.read_text(encoding="utf-8"))["counters"]

            c1 = run_check("cold")
            self.assertEqual(c1["pkg_snapshot_misses"], 2, c1)
            c2 = run_check("warm")
            self.assertEqual(c2["pkg_snapshot_hits"], 2, c2)

            # 1) Change private fn called from exported generic fn -> must invalidate `mid`.
            dep_lib.write_text(
                "module lib;\n\n"
                "struct SecretBox {\n"
                "    val: i32;\n"
                "}\n\n"
                "fn priv_scale(v: i32): i32 {\n"
                "    return v + 9;\n"
                "}\n\n"
                "pub struct Config {\n"
                "    pub timeout: i32 = 10;\n"
                "}\n\n"
                "pub fn generic_use<T>(x: T): i32 {\n"
                "    let b = SecretBox { val: priv_scale(4) };\n"
                "    return b.val;\n"
                "}\n",
                encoding="utf-8",
            )
            os.utime(dep_lib, ns=(old_ns + 1_000_000_000, old_ns + 1_000_000_000))
            c3 = run_check("priv_helper_in_generic")
            self.assertEqual(c3["pkg_snapshot_misses"], 2, c3)
            self.assertEqual(c3["pkg_snapshot_hits"], 0, c3)

            # 2) Change struct field default -> must invalidate `mid`.
            dep_lib.write_text(
                "module lib;\n\n"
                "struct SecretBox {\n"
                "    val: i32;\n"
                "}\n\n"
                "fn priv_scale(v: i32): i32 {\n"
                "    return v + 9;\n"
                "}\n\n"
                "pub struct Config {\n"
                "    pub timeout: i32 = 25;\n"
                "}\n\n"
                "pub fn generic_use<T>(x: T): i32 {\n"
                "    let b = SecretBox { val: priv_scale(4) };\n"
                "    return b.val;\n"
                "}\n",
                encoding="utf-8",
            )
            os.utime(dep_lib, ns=(old_ns + 2_000_000_000, old_ns + 2_000_000_000))
            c4 = run_check("field_default")
            self.assertEqual(c4["pkg_snapshot_misses"], 2, c4)
            self.assertEqual(c4["pkg_snapshot_hits"], 0, c4)

            # 3) Error inside non-entry dep module refuses caching `.agnipkgmod`.
            bad_cache = ws / "bad_cache"
            (dep_dir / "src" / "sub.agni").write_text(
                "module sub;\npub fn broken(): i32 { return true; }\n",
                encoding="utf-8",
            )
            dep_lib.write_text(
                "module lib;\nimport sub;\npub fn generic_use<T>(x: T): i32 { return sub.broken(); }\n"
                "pub struct Config { pub timeout: i32 = 25; }\n",
                encoding="utf-8",
            )
            os.utime(dep_lib, ns=(old_ns + 3_000_000_000, old_ns + 3_000_000_000))
            bad_res = subprocess.run(
                [
                    str(agni),
                    "check",
                    "--manifest-path",
                    str(app_dir / "agni.toml"),
                    "--offline",
                    "--cache-dir",
                    str(bad_cache),
                ],
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertNotEqual(bad_res.returncode, 0)
            pkg_snaps = list((bad_cache / "packages").glob("*.agnipkgmod")) if (bad_cache / "packages").exists() else []
            self.assertEqual(pkg_snaps, [], f"broken non-entry module must not cache: {pkg_snaps}")

    def test_pkg_snapshot_parametric_entry_methods_and_tuples(self) -> None:
        """Cross-package hydration must preserve entry-module parametric instances (e.g. Handle<R>)
        and primitive/stdlib tuples + std instances (e.g. (u16, u16), (ArrayList<String?>, i32))."""
        agni = BUILD_DIR / f"agni{EXE}"
        self.assertTrue(agni.is_file(), f"missing {agni}")
        with tempfile.TemporaryDirectory(prefix="l4_9_entry_tup_") as tmp:
            ws = Path(tmp)
            dep_dir = ws / "dep"
            app_dir = ws / "app"
            cache_dir = ws / "cache"
            (dep_dir / "src").mkdir(parents=True)
            (app_dir / "src").mkdir(parents=True)

            (dep_dir / "agni.toml").write_text(
                '[package]\nname = "dep"\nversion = "0.1.0"\nedition = "2026"\n',
                encoding="utf-8",
            )
            dep_lib = dep_dir / "src" / "lib.agni"
            dep_lib.write_text(
                "module lib;\n"
                "import std::collection::ArrayList;\n"
                "import std::string::String;\n"
                "import std::collection::SmallList;\n"
                "import std::reflect::TypeId;\n\n"
                "pub struct Scope { resolving: SmallList<TypeId, 8>; }\n"
                "drop fn Scope(self: &mut Scope) {}\n"
                "pub fn create(): Scope {\n"
                "    return Scope { resolving: SmallList<TypeId, 8>::new() };\n"
                "}\n"
                "pub fn trim<T>(x: T): usize {\n"
                "    var line = ArrayList<u8>::new();\n"
                "    line.push(7);\n"
                "    line.truncate(line.len() - 1);\n"
                "    return line.len();\n"
                "}\n"
                "pub struct Handle<linear R> {\n"
                "    value: R;\n"
                "}\n\n"
                "pub move fn Handle.join(): R {\n"
                "    return self.value;\n"
                "}\n\n"
                "pub fn make_handle<linear R>(v: R): Handle<R> {\n"
                "    return Handle<R> { value: move v };\n"
                "}\n\n"
                "pub fn bounds(): (u16, u16) {\n"
                "    return (10, 27);\n"
                "}\n\n"
                "pub fn pair_list(): (ArrayList<String?>, i32) {\n"
                "    var xs = ArrayList<String?>::new();\n"
                "    xs.push(null);\n"
                "    return (move xs, 5);\n"
                "}\n",
                encoding="utf-8",
            )
            (app_dir / "agni.toml").write_text(
                '[package]\nname = "app"\nversion = "0.1.0"\nedition = "2026"\n\n'
                '[dependencies]\ndep = { path = "../dep" }\n',
                encoding="utf-8",
            )
            app_main = app_dir / "src" / "main.agni"
            app_main.write_text(
                "module main;\nimport dep;\nfn main(): i32 { return 0; }\n",
                encoding="utf-8",
            )

            env = {
                **fixture_env(),
                "AGNI_DAEMON": "0",
                "AGNI_STD_CACHE": "off",
                "AGNI_PKG_SNAPSHOT": "on",
            }
            fetch_res = subprocess.run(
                [str(agni), "fetch", "--manifest-path", str(app_dir / "agni.toml")],
                env=env,
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(fetch_res.returncode, 0, fetch_res.stdout + fetch_res.stderr)

            old_ns = time.time_ns() - 5_000_000_000
            for p in (dep_lib, app_main):
                os.utime(p, ns=(old_ns, old_ns))

            def run_cmd(subcmd: str, step: str, cache: Path = cache_dir,
                        std_cache: Path | None = None) -> dict:
                tim_path = ws / f"timings_{subcmd}_{step}.json"
                res = subprocess.run(
                    [
                        str(agni),
                        subcmd,
                        "--manifest-path",
                        str(app_dir / "agni.toml"),
                        "--offline",
                        "--cache-dir",
                        str(cache),
                        "--timings",
                        str(tim_path),
                    ],
                    env=env if std_cache is None else {
                        **env, "AGNI_STD_CACHE": str(std_cache), "AGNI_STD_SNAPSHOT": "on",
                    },
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(
                    res.returncode, 0, f"{subcmd}/{step} failed:\n{res.stdout}\n{res.stderr}"
                )
                return json.loads(tim_path.read_text(encoding="utf-8"))["counters"]

            c1 = run_cmd("check", "cold")
            self.assertEqual(c1["pkg_snapshot_misses"], 1, c1)

            # Edit app so `check` and `build` run fresh against hydrated `dep.agnipkgmod`:
            # - generic wrapper calls `.join()` on entry-unit parametric `Handle<R>`
            # - tuple destructuring consumes `(u16, u16)` and `(ArrayList<String?>, i32)`
            app_main.write_text(
                "module main;\n"
                "import dep;\n\n"
                "fn relay<linear T>(v: T): T {\n"
                "    return (dep::make_handle<T>(move v)).join();\n"
                "}\n\n"
                "fn main(): i32 {\n"
                # Hydrated generics must retain the two-phase method receiver and
                # the concrete destructor of a field with a const generic argument.
                "    if (dep::trim(1) != 0) { return 1; }\n"
                "    let scope = dep::create();\n"
                "    let (a, b) = dep::bounds();\n"
                "    let (xs, k) = dep::pair_list();\n"
                "    discard move xs;\n"
                "    return relay<i32>((a as i32) + (b as i32) + k);\n"
                "}\n",
                encoding="utf-8",
            )
            c2 = run_cmd("check", "warm")
            self.assertEqual(c2["pkg_snapshot_hits"], 1, c2)
            self.assertGreaterEqual(c2["pkg_snapshot_hydrated_modules"], 1, c2)

            b1 = run_cmd("build", "warm_build")
            self.assertEqual(b1["pkg_snapshot_hits"], 1, b1)
            self.assertGreaterEqual(b1["pkg_snapshot_hydrated_modules"], 1, b1)

            def run_app(cache: Path) -> None:
                run_exe = subprocess.run(
                    [
                        str(agni),
                        "run",
                        "--manifest-path",
                        str(app_dir / "agni.toml"),
                        "--offline",
                        "--cache-dir",
                        str(cache),
                    ],
                    env=env,
                    capture_output=True,
                    timeout=30,
                )
                self.assertEqual(run_exe.returncode, 42, run_exe.stderr)

            run_app(cache_dir)

            # Write a fresh package snapshot while std is hydrated, then consume
            # that package without the std snapshot. The drop-only app reaches
            # lowering even if the full app fails earlier on tuple identity.
            std_cache = ws / "std"
            run_cmd("check", "seed_std", ws / "seed", std_cache)
            for case, text in (
                ("tuples", app_main.read_text(encoding="utf-8")),
                ("drop", "module main;\nimport dep;\n"
                         "fn main(): i32 { let scope = dep::create(); return 42; }\n"),
            ):
                with self.subTest(case=case):
                    app_main.write_text(text, encoding="utf-8")
                    cache = ws / case
                    checked = run_cmd("check", case, cache, std_cache)
                    self.assertEqual(checked["std_snapshot_hit"], 1, checked)
                    self.assertEqual(checked["pkg_snapshot_misses"], 1, checked)
                    self.assertEqual(checked["pkg_snapshot_hits"], 0, checked)
                    self.assertGreaterEqual(checked["pkg_snapshot_hydrated_modules"], 1, checked)
                    built = run_cmd("build", case, cache)
                    self.assertEqual(built["std_snapshot_hit"], 0, built)
                    self.assertEqual(built["pkg_snapshot_hits"], 1, built)
                    self.assertGreaterEqual(built["pkg_snapshot_hydrated_modules"], 1, built)
                    run_app(cache)

    def test_pkg_snapshot_excludes_std_ordered_map_and_preserves_pkg_conformance_homes(self) -> None:
        agni = BUILD_DIR / f"agni{EXE}"
        self.assertTrue(agni.is_file(), f"missing {agni}")
        with tempfile.TemporaryDirectory(prefix="agni_l4_9_pkg_std_iso_") as tmp:
            ws = Path(tmp)
            leaf_dir = ws / "leaf"
            mid_dir = ws / "mid"
            app_dir = ws / "app"
            cache_dir = ws / "cache"
            for d in (leaf_dir / "src", mid_dir / "src", app_dir / "src"):
                d.mkdir(parents=True)

            (leaf_dir / "agni.toml").write_text(
                '[package]\nname = "leaf"\nversion = "0.1.0"\nedition = "2026"\n',
                encoding="utf-8",
            )
            leaf_lib = leaf_dir / "src" / "lib.agni"
            leaf_lib.write_text(
                "module lib;\n"
                "import std::hash::Hash;\n"
                "import std::hash::SipHash13;\n"
                "import std::ops::Eq;\n\n"
                "pub struct ConnKey: Eq, Hash, Copy, Plain {\n"
                "    pub id: u32;\n"
                "}\n\n"
                "pub fn ConnKey::new(id: u32): Self {\n"
                "    return ConnKey { id: id };\n"
                "}\n\n"
                "pub fn ConnKey.eq(other: &Self): bool {\n"
                "    return self.id == other.id;\n"
                "}\n\n"
                "pub fn ConnKey.hash(h: &mut SipHash13) {\n"
                "    h.write_u32(self.id);\n"
                "}\n",
                encoding="utf-8",
            )

            (mid_dir / "agni.toml").write_text(
                '[package]\nname = "mid"\nversion = "0.1.0"\nedition = "2026"\n\n'
                '[dependencies]\nleaf = { path = "../leaf" }\n',
                encoding="utf-8",
            )
            mid_lib = mid_dir / "src" / "lib.agni"
            mid_lib.write_text(
                "module lib;\n"
                "import std::collection::hash_map::Map;\n"
                "import std::collection::ordered_map::OrderedMap;\n"
                "import std::http::message::Request;\n"
                "import std::http::server;\n"
                "import std::json::typed;\n"
                "import std::json::writer::Format;\n"
                "import std::string::String;\n"
                "import leaf::lib::ConnKey;\n\n"
                "pub fn split_exchange(ex: server::Exchange): Request {\n"
                "    let (req, _body, _ctx) = (move ex).into_parts();\n"
                "    return move req;\n"
                "}\n\n"
                "pub fn probe_mid(k: ConnKey): i32 {\n"
                "    var m: Map<ConnKey, i32> = Map::new();\n"
                "    discard m.insert(k, 7);\n"
                "    let om: OrderedMap<String, String> = OrderedMap::new();\n"
                "    let s = match typed::encode_with<OrderedMap<String, String>>(&om, Format::compact()) { ok(v) => move v, err(_) => String::new(), };\n"
                "    discard typed::decode<OrderedMap<String, String>>(\"{}\");\n"
                "    if let v = m.get(&k) {\n"
                "        return (s.len() as i32) + *v;\n"
                "    }\n"
                "    return 0;\n"
                "}\n",
                encoding="utf-8",
            )

            (app_dir / "agni.toml").write_text(
                '[package]\nname = "app"\nversion = "0.1.0"\nedition = "2026"\n\n'
                '[dependencies]\nleaf = { path = "../leaf" }\nmid = { path = "../mid" }\n',
                encoding="utf-8",
            )
            app_main = app_dir / "src" / "main.agni"
            app_main.write_text(
                "module main;\nimport leaf::lib::ConnKey;\nimport mid::lib as m;\n"
                "fn main(): i32 {\n    return m::probe_mid(ConnKey::new(1)) - 1;\n}\n",
                encoding="utf-8",
            )

            env = {
                **fixture_env(),
                "AGNI_DAEMON": "0",
                "AGNI_STD_CACHE": "off",
                "AGNI_PKG_SNAPSHOT": "on",
            }
            fetch_res = subprocess.run(
                [str(agni), "fetch", "--manifest-path", str(app_dir / "agni.toml")],
                env=env,
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(fetch_res.returncode, 0, fetch_res.stdout + fetch_res.stderr)

            old_ns = time.time_ns() - 5_000_000_000
            for p in (leaf_lib, mid_lib, app_main):
                os.utime(p, ns=(old_ns, old_ns))

            def run_cmd(subcmd: str, step: str) -> dict:
                tim_path = ws / f"timings_{subcmd}_{step}.json"
                res = subprocess.run(
                    [
                        str(agni),
                        subcmd,
                        "--manifest-path",
                        str(app_dir / "agni.toml"),
                        "--offline",
                        "--cache-dir",
                        str(cache_dir),
                        "--timings",
                        str(tim_path),
                    ],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(
                    res.returncode, 0, f"{subcmd}/{step} failed:\n{res.stdout}\n{res.stderr}"
                )
                return json.loads(tim_path.read_text(encoding="utf-8"))["counters"]

            c1 = run_cmd("check", "cold")
            self.assertEqual(c1["pkg_snapshot_misses"], 2, c1)

            # Edit app so `check` and `build` run fresh against hydrated `leaf`/`mid` snapshots
            # while generating `OrderedMap<K, V>` typed Decode/Encode and `Exchange.into_parts`
            # plus `Map<ConnKey, i32>` and `==` conformance queries in the entry package.
            app_main.write_text(
                "module main;\n"
                "import std::collection::hash_map::Map;\n"
                "import std::collection::ordered_map::OrderedMap;\n"
                "import std::http::message::Request;\n"
                "import std::http::server;\n"
                "import std::json::typed;\n"
                "import std::json::writer::Format;\n"
                "import std::string::String;\n"
                "import leaf::lib::ConnKey;\n"
                "import mid::lib as m;\n\n"
                "struct CreateBody: typed::Decode {\n"
                "    pub title: String;\n"
                "    pub tags: OrderedMap<String, String>?;\n"
                "}\n\n"
                "struct ItemOut: typed::Encode {\n"
                "    pub id: i32;\n"
                "    pub tags: OrderedMap<String, String>;\n"
                "}\n\n"
                "fn split_app_exchange(ex: server::Exchange): Request {\n"
                "    let (req, _body, _ctx) = (move ex).into_parts();\n"
                "    return move req;\n"
                "}\n\n"
                "fn main(): i32 {\n"
                "    let k1 = ConnKey::new(5);\n"
                "    let k2 = ConnKey::new(5);\n"
                "    var mp: Map<ConnKey, i32> = Map::new();\n"
                "    discard mp.insert(k1, 30);\n"
                "    let out = ItemOut { id: 1, tags: OrderedMap::new() };\n"
                "    let s = match typed::encode_with<ItemOut>(&out, Format::compact()) { ok(v) => move v, err(_) => String::new(), };\n"
                "    discard typed::decode<CreateBody>(\"{\\\"title\\\":\\\"ok\\\"}\");\n"
                "    if (k1 == k2 && s.len() > 0) {\n"
                "        if let v = mp.get(&k2) {\n"
                "            return *v + 12;\n"
                "        }\n"
                "    }\n"
                "    return 1;\n"
                "}\n",
                encoding="utf-8",
            )
            c2 = run_cmd("check", "warm")
            self.assertEqual(c2["pkg_snapshot_hits"], 2, c2)
            self.assertGreaterEqual(c2["pkg_snapshot_hydrated_modules"], 2, c2)

            b1 = run_cmd("build", "warm_build")
            self.assertEqual(b1["pkg_snapshot_hits"], 2, b1)
            self.assertGreaterEqual(b1["pkg_snapshot_hydrated_modules"], 2, b1)
            run_exe = subprocess.run(
                [
                    str(agni),
                    "run",
                    "--manifest-path",
                    str(app_dir / "agni.toml"),
                    "--offline",
                    "--cache-dir",
                    str(cache_dir),
                ],
                env=env,
                capture_output=True,
                timeout=30,
            )
            self.assertEqual(run_exe.returncode, 42)


if __name__ == "__main__":
    unittest.main()
