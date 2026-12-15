"""L5.2 export index tests: sqluuid closure <= uuid + 2, warm snapshot hit, coherence, and tamper refusal."""

import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
STDLIB_ROOT = ROOT / "stdlib"
EXE = ".exe" if os.name == "nt" else ""


def find_agnic() -> pathlib.Path:
    candidates = []
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        arg_path = pathlib.Path(sys.argv[1])
        if arg_path.is_file():
            sys.argv.pop(1)
            candidates.append(arg_path.resolve())
    for key in ("AGNI_COMPILER", "CRUX_BIN"):
        if env := os.environ.get(key):
            candidates.append(pathlib.Path(env))
    candidates.extend(
        (
            ROOT / "build-release" / f"agnic{EXE}",
            ROOT / "build-debug" / f"agnic{EXE}",
            ROOT / "build" / f"agnic{EXE}",
        )
    )
    for cand in candidates:
        if cand.is_file():
            return cand
    raise RuntimeError("agnic binary not found")


AGNIC = find_agnic()


def run_agnic(args, cwd, env_extra=None):
    env = os.environ.copy()
    env.pop("AGNI_STD_CACHE", None)
    env["AGNI_DAEMON"] = "0"
    env["CRUX_DAEMON"] = "0"
    if env_extra:
        env.update(env_extra)
    return subprocess.run(
        [str(AGNIC), *args],
        cwd=str(cwd),
        env=env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=180,
    )


def measure_modules_checked(td: pathlib.Path, label: str, code: str, target: str) -> int:
    src = td / f"{label}_{target}.agni"
    timings = td / f"{label}_{target}.json"
    src.write_text(code, encoding="utf-8")
    res = run_agnic(
        [
            "check",
            str(src),
            "--std-root",
            str(STDLIB_ROOT),
            "--target",
            target,
            "--cache-root",
            str(td / f"cache_{label}_{target}"),
            "--no-incremental",
            "--no-daemon",
            "--timings",
            str(timings),
        ],
        cwd=td,
        env_extra={"AGNI_STD_SNAPSHOT": "off"},
    )
    if res.returncode != 0:
        raise AssertionError((label, target, res.stdout, res.stderr))
    return json.loads(timings.read_text(encoding="utf-8"))["counters"]["modules_checked"]


class ExportIndexTests(unittest.TestCase):
    def test_sqluuid_closure_matches_uuid_plus_at_most_two(self) -> None:
        with tempfile.TemporaryDirectory(prefix="l5_2_closure_") as td:
            td_path = pathlib.Path(td)
            for target in ("windows-x64", "linux-x64", "macos-arm64"):
                with self.subTest(target=target):
                    uuid_n = measure_modules_checked(
                        td_path,
                        "uuid",
                        "module app;\nimport std::uuid::Uuid;\n"
                        "fn main(): i32 { let u = Uuid.nil(); return if u.is_nil() { 0 } else { 1 }; }\n",
                        target,
                    )
                    sql_uuid_n = measure_modules_checked(
                        td_path,
                        "sqluuid",
                        "module app;\nimport std::sql::Uuid;\n"
                        "fn main(): i32 { let u = Uuid.nil(); return if u.is_nil() { 0 } else { 1 }; }\n",
                        target,
                    )
                    sqltypes_uuid_n = measure_modules_checked(
                        td_path,
                        "sqltypes_uuid",
                        "module app;\nimport std::sql::types::Uuid;\n"
                        "fn main(): i32 { let u = Uuid.nil(); return if u.is_nil() { 0 } else { 1 }; }\n",
                        target,
                    )
                    self.assertLessEqual(sql_uuid_n, uuid_n + 2, (target, sql_uuid_n, uuid_n))
                    self.assertLessEqual(
                        sqltypes_uuid_n, uuid_n + 2, (target, sqltypes_uuid_n, uuid_n)
                    )

            facade_n = measure_modules_checked(
                td_path,
                "sql_facade",
                "module app;\nimport std::sql;\n"
                "fn main(): i32 { let u = sql::Uuid.nil(); return if u.is_nil() { 0 } else { 1 }; }\n",
                "windows-x64",
            )
            # Post-L5.7 decoupling (`std::sql` no longer bundles concrete drivers), `std::sql`
            # drops from >=100 to ~65 modules while remaining much wider than `std::sql::Uuid`.
            self.assertGreaterEqual(facade_n, 50, facade_n)
            self.assertGreater(facade_n, sql_uuid_n + 20, (facade_n, sql_uuid_n))

    def test_sqluuid_warm_snapshot_union_merge_and_corruption_refusal(self) -> None:
        with tempfile.TemporaryDirectory(prefix="l5_2_snap_") as td:
            td_path = pathlib.Path(td)
            std_cache = td_path / "std_cache"
            env_on = {
                "AGNI_STD_CACHE": str(std_cache),
                "AGNI_STD_SNAPSHOT": "on",
                "CRUX_INTERNAL_STD_SNAPSHOT_STRICT": "1",
            }

            uuid_src = td_path / "uuid.agni"
            uuid_src.write_text(
                "module app;\nimport std::uuid::Uuid;\n"
                "fn main(): i32 { let u = Uuid.nil(); return if u.is_nil() { 0 } else { 1 }; }\n",
                encoding="utf-8",
            )
            sql_src = td_path / "sqluuid.agni"
            sql_src.write_text(
                "module app;\nimport std::sql::Uuid;\n"
                "fn main(): i32 { let u = Uuid.nil(); return if u.is_nil() { 0 } else { 1 }; }\n",
                encoding="utf-8",
            )

            # 1. Seed snapshot with uuid, then hydrate + add export route via sqluuid.
            r_u = run_agnic(
                [
                    "build",
                    str(uuid_src),
                    "-o",
                    str(td_path / f"u{EXE}"),
                    "--cache-root",
                    str(td_path / "cu"),
                    "--timings",
                    str(td_path / "tu.json"),
                ],
                cwd=td_path,
                env_extra=env_on,
            )
            self.assertEqual(r_u.returncode, 0, (r_u.stdout, r_u.stderr))

            t_s1 = td_path / "s1.json"
            r_s1 = run_agnic(
                [
                    "build",
                    str(sql_src),
                    "-o",
                    str(td_path / f"s1{EXE}"),
                    "--cache-root",
                    str(td_path / "cs1"),
                    "--timings",
                    str(t_s1),
                ],
                cwd=td_path,
                env_extra=env_on,
            )
            self.assertEqual(r_s1.returncode, 0, (r_s1.stdout, r_s1.stderr))
            c_s1 = json.loads(t_s1.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(c_s1["std_snapshot_hit"], 1, c_s1)

            # 2. Cold sqluuid in fresh cache writes export_routes directly; second warm sqluuid hits.
            std_cache2 = td_path / "std_cache2"
            env_on2 = {**env_on, "AGNI_STD_CACHE": str(std_cache2)}
            t_cold = td_path / "cold.json"
            exe_cold = td_path / f"cold{EXE}"
            r_cold = run_agnic(
                [
                    "build",
                    str(sql_src),
                    "-o",
                    str(exe_cold),
                    "--cache-root",
                    str(td_path / "ccold"),
                    "--timings",
                    str(t_cold),
                ],
                cwd=td_path,
                env_extra=env_on2,
            )
            self.assertEqual(r_cold.returncode, 0, (r_cold.stdout, r_cold.stderr))
            c_cold = json.loads(t_cold.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(c_cold["std_snapshot_hit"], 0, c_cold)
            self.assertLessEqual(c_cold["modules_checked"], 27, c_cold)

            t_warm = td_path / "warm.json"
            exe_warm = td_path / f"warm{EXE}"
            r_warm = run_agnic(
                [
                    "build",
                    str(sql_src),
                    "-o",
                    str(exe_warm),
                    "--cache-root",
                    str(td_path / "cwarm"),
                    "--timings",
                    str(t_warm),
                ],
                cwd=td_path,
                env_extra=env_on2,
            )
            self.assertEqual(r_warm.returncode, 0, (r_warm.stdout, r_warm.stderr))
            c_warm = json.loads(t_warm.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(c_warm["std_snapshot_hit"], 1, c_warm)
            self.assertEqual(c_warm["modules_checked"], 1, c_warm)
            self.assertEqual(c_warm["std_bodies_checked"], 0, c_warm)
            self.assertEqual(subprocess.run([str(exe_warm)], check=False).returncode, 0)

            # 3. Corrupt export index / header bytes in .cxmod -> strict refusal + self-heal.
            snap_files = list((std_cache2 / "snapshot").glob("*.cxmod"))
            self.assertTrue(snap_files)
            for sf in snap_files:
                raw = bytearray(sf.read_bytes())
                # Tamper byte near index table (right after 48B header + 64B digests)
                raw[min(len(raw) - 1, 140)] ^= 0x55
                sf.write_bytes(bytes(raw))
            t_bad = td_path / "bad.json"
            r_bad = run_agnic(
                [
                    "build",
                    str(sql_src),
                    "-o",
                    str(td_path / f"bad{EXE}"),
                    "--cache-root",
                    str(td_path / "cbad"),
                    "--timings",
                    str(t_bad),
                ],
                cwd=td_path,
                env_extra=env_on2,
            )
            self.assertEqual(r_bad.returncode, 0, (r_bad.stdout, r_bad.stderr))
            self.assertEqual(
                json.loads(t_bad.read_text(encoding="utf-8"))["counters"]["std_snapshot_hit"], 0
            )
            t_heal = td_path / "heal.json"
            r_heal = run_agnic(
                [
                    "build",
                    str(sql_src),
                    "-o",
                    str(td_path / f"heal{EXE}"),
                    "--cache-root",
                    str(td_path / "cheal"),
                    "--timings",
                    str(t_heal),
                ],
                cwd=td_path,
                env_extra=env_on2,
            )
            self.assertEqual(r_heal.returncode, 0, (r_heal.stdout, r_heal.stderr))
            c_heal = json.loads(t_heal.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(c_heal["std_snapshot_hit"], 1, c_heal)
            self.assertEqual(c_heal["modules_checked"], 1, c_heal)

    def test_reexport_coherence_impls_and_error_parity(self) -> None:
        with tempfile.TemporaryDirectory(prefix="l5_2_coherence_") as td:
            td_path = pathlib.Path(td)

            # 1. std::sql::Uuid retains all impls (Eq, Hash, Parse, Order) and unifies with std::uuid::Uuid.
            coh_src = td_path / "std_coh.agni"
            coh_exe = td_path / f"std_coh{EXE}"
            coh_src.write_text(
                "module app;\n"
                "import std::sql::Uuid;\n"
                "import std::uuid::Uuid as DirectUuid;\n"
                "import std::hash::SipHash13;\n"
                "import std::ops::Ordering;\n"
                "fn same(a: Uuid, b: DirectUuid): bool { return a == b; }\n"
                "fn main(): i32 {\n"
                "    let a = Uuid.nil();\n"
                "    let b = DirectUuid.nil();\n"
                "    if (!same(a, b)) { return 1; }\n"
                "    match a.compare(&b) {\n"
                "        .equal => {},\n"
                "        _ => { return 2; },\n"
                "    }\n"
                "    var h1 = SipHash13.new();\n"
                "    var h2 = SipHash13.new();\n"
                "    a.hash(&mut h1);\n"
                "    b.hash(&mut h2);\n"
                "    if (h1.finish() != h2.finish()) { return 3; }\n"
                "    match Uuid.parse(\"00000000-0000-0000-0000-000000000000\") {\n"
                "        ok(p) => { if (p != a) { return 4; } },\n"
                "        err(_) => { return 5; },\n"
                "    }\n"
                "    return 0;\n"
                "}\n",
                encoding="utf-8",
            )
            r_coh = run_agnic(["build", str(coh_src), "-o", str(coh_exe)], cwd=td_path)
            self.assertEqual(r_coh.returncode, 0, (r_coh.stdout, r_coh.stderr))
            self.assertEqual(subprocess.run([str(coh_exe)], check=False).returncode, 0)

            # 2. Multi-hop user facade (mid1 -> mid2 -> def) avoids loading unrelated heavy_dep module
            #    while preserving impl Show on Token and catching E0110/E0111/E0415/E0901 cleanly.
            (td_path / "iface.agni").write_text(
                "module iface;\npub interface Show { fn code(self: &Self): i32; }\n",
                encoding="utf-8",
            )
            (td_path / "def.agni").write_text(
                "module def;\nimport iface::Show;\n"
                "pub struct Token impl Show, Copy { pub val: i32; }\n"
                "pub fn Token.code(self: &Self): i32 { return self.val; }\n"
                "fn secret(): i32 { return 99; }\n",
                encoding="utf-8",
            )
            (td_path / "broken_heavy.agni").write_text(
                "module broken_heavy;\n// Intentional unused invalid syntax if loaded!\nfn bad(: { }\n",
                encoding="utf-8",
            )
            (td_path / "mid2.agni").write_text(
                "module mid2;\npub import def::Token;\npub import def::secret;\n",
                encoding="utf-8",
            )
            (td_path / "mid1.agni").write_text(
                "module mid1;\nimport iface::Show;\n"
                "pub import mid2::Token;\n"
                "pub import mid2::secret;\n"
                "import broken_heavy;\n",
                encoding="utf-8",
            )
            user_ok = td_path / "user_ok.agni"
            user_exe = td_path / f"user_ok{EXE}"
            user_ok.write_text(
                "module user_ok;\nimport mid1::Token;\nimport iface::Show;\n"
                "fn render<ref T: Show>(x: &T): i32 { return x.code(); }\n"
                "fn main(): i32 { let t = Token { val: 42 }; return render(&t) - 42; }\n",
                encoding="utf-8",
            )
            r_uok = run_agnic(
                ["build", str(user_ok), "--module-root", str(td_path), "-o", str(user_exe)],
                cwd=td_path,
            )
            # Notice broken_heavy.agni MUST NOT be loaded when importing mid1::Token!
            self.assertEqual(r_uok.returncode, 0, (r_uok.stdout, r_uok.stderr))
            self.assertEqual(subprocess.run([str(user_exe)], check=False).returncode, 0)

            # Private symbol re-export -> E0111
            user_priv = td_path / "user_priv.agni"
            user_priv.write_text(
                "module user_priv;\nimport mid1::secret;\nfn main(): i32 { return secret(); }\n",
                encoding="utf-8",
            )
            r_priv = run_agnic(
                ["check", str(user_priv), "--module-root", str(td_path), "--format", "json"],
                cwd=td_path,
            )
            self.assertNotEqual(r_priv.returncode, 0)
            self.assertIn(
                "E0111", {d["code"] for d in json.loads(r_priv.stdout)["diagnostics"]}
            )

            # Non-pub intermediate import -> E0110
            (td_path / "mid_nonpub.agni").write_text(
                "module mid_nonpub;\nimport def::Token;\n", encoding="utf-8"
            )
            user_np = td_path / "user_np.agni"
            user_np.write_text(
                "module user_np;\nimport mid_nonpub::Token;\nfn main(): i32 { return 0; }\n",
                encoding="utf-8",
            )
            r_np = run_agnic(
                ["check", str(user_np), "--module-root", str(td_path), "--format", "json"],
                cwd=td_path,
            )
            self.assertNotEqual(r_np.returncode, 0)
            self.assertIn("E0110", {d["code"] for d in json.loads(r_np.stdout)["diagnostics"]})

            # Orphan impl rejection in intermediate re-exporting module -> E0415
            (td_path / "mid_orphan.agni").write_text(
                "module mid_orphan;\npub import def::Token;\nimport iface::Show;\nToken impl Show;\n",
                encoding="utf-8",
            )
            user_orph = td_path / "user_orph.agni"
            user_orph.write_text(
                "module user_orph;\nimport mid_orphan::Token;\nfn main(): i32 { return 0; }\n",
                encoding="utf-8",
            )
            r_orph = run_agnic(
                ["check", str(user_orph), "--module-root", str(td_path), "--format", "json"],
                cwd=td_path,
            )
            self.assertNotEqual(r_orph.returncode, 0)
            self.assertIn("E0415", {d["code"] for d in json.loads(r_orph.stdout)["diagnostics"]})

            # Cyclic pub import -> E0901
            (td_path / "cyc_a.agni").write_text(
                "module cyc_a;\npub import cyc_b::X;\n", encoding="utf-8"
            )
            (td_path / "cyc_b.agni").write_text(
                "module cyc_b;\npub import cyc_a::X;\n", encoding="utf-8"
            )
            user_cyc = td_path / "user_cyc.agni"
            user_cyc.write_text(
                "module user_cyc;\nimport cyc_a::X;\nfn main(): i32 { return 0; }\n",
                encoding="utf-8",
            )
            r_cyc = run_agnic(
                ["check", str(user_cyc), "--module-root", str(td_path), "--format", "json"],
                cwd=td_path,
            )
            self.assertNotEqual(r_cyc.returncode, 0)
            self.assertIn("E0901", {d["code"] for d in json.loads(r_cyc.stdout)["diagnostics"]})

            # Active self-cycle via non-loaded re-export hop: active_a -> active_mid -> active_a::Val
            (td_path / "active_mid.agni").write_text(
                "module active_mid;\npub import active_a::val;\n", encoding="utf-8"
            )
            active_a = td_path / "active_a.agni"
            active_a.write_text(
                "module active_a;\nimport active_mid::val as m_val;\n"
                "pub fn val(): i32 { return 1; }\n"
                "fn main(): i32 { return m_val(); }\n",
                encoding="utf-8",
            )
            r_act = run_agnic(
                ["check", str(active_a), "--module-root", str(td_path), "--format", "json"],
                cwd=td_path,
            )
            self.assertNotEqual(r_act.returncode, 0)
            self.assertIn("E0901", {d["code"] for d in json.loads(r_act.stdout)["diagnostics"]})

            # Uncaught Stop in select_target on intermediate hop must surface E0121 cleanly
            (td_path / "bad_tgt_hop.agni").write_text(
                "module bad_tgt_hop;\n"
                "@target::os(\"no_such_os_target\")\n"
                "pub import def::Token;\n",
                encoding="utf-8",
            )
            user_bt = td_path / "user_bt.agni"
            user_bt.write_text(
                "module user_bt;\nimport bad_tgt_hop::Token;\nfn main(): i32 { return 0; }\n",
                encoding="utf-8",
            )
            r_bt = run_agnic(
                ["check", str(user_bt), "--module-root", str(td_path), "--format", "json"],
                cwd=td_path,
            )
            self.assertNotEqual(r_bt.returncode, 0)
            self.assertIn("E0121", {d["code"] for d in json.loads(r_bt.stdout)["diagnostics"]})

    def test_bypassed_hops_in_depfile_and_incremental_invalidation(self) -> None:
        with tempfile.TemporaryDirectory(prefix="l5_2_incr_") as td:
            td_path = pathlib.Path(td)
            cache = td_path / "cache"
            dep_path = td_path / "app.d"
            exe = td_path / f"app{EXE}"

            (td_path / "def1.agni").write_text(
                "module def1;\npub fn answer(): i32 { return 10; }\n", encoding="utf-8"
            )
            (td_path / "def2.agni").write_text(
                "module def2;\npub fn answer(): i32 { return 20; }\n", encoding="utf-8"
            )
            hop_mid2 = td_path / "hop_mid2.agni"
            hop_mid2.write_text("module hop_mid2;\npub import def1::answer;\n", encoding="utf-8")
            hop_mid1 = td_path / "hop_mid1.agni"
            hop_mid1.write_text(
                "module hop_mid1;\npub import hop_mid2::answer;\n", encoding="utf-8"
            )
            app = td_path / "app.agni"
            app.write_text(
                "module app;\nimport hop_mid1::answer;\nfn main(): i32 { return answer(); }\n",
                encoding="utf-8",
            )

            b1 = run_agnic(
                [
                    "build",
                    str(app),
                    "--module-root",
                    str(td_path),
                    "-o",
                    str(exe),
                    "--cache-root",
                    str(cache),
                    "--emit-deps",
                    str(dep_path),
                ],
                cwd=td_path,
            )
            self.assertEqual(b1.returncode, 0, (b1.stdout, b1.stderr))
            self.assertEqual(subprocess.run([str(exe)], check=False).returncode, 10)
            deps_text = dep_path.read_text(encoding="utf-8")
            self.assertIn("hop_mid1.agni", deps_text)
            self.assertIn("hop_mid2.agni", deps_text)
            self.assertIn("def1.agni", deps_text)

            # Mutate bypassed intermediate hop_mid2.agni -> incremental build MUST recompile and exit 20.
            hop_mid2.write_text("module hop_mid2;\npub import def2::answer;\n", encoding="utf-8")
            b2 = run_agnic(
                [
                    "build",
                    str(app),
                    "--module-root",
                    str(td_path),
                    "-o",
                    str(exe),
                    "--cache-root",
                    str(cache),
                    "--emit-deps",
                    str(dep_path),
                ],
                cwd=td_path,
            )
            self.assertEqual(b2.returncode, 0, (b2.stdout, b2.stderr))
            self.assertEqual(subprocess.run([str(exe)], check=False).returncode, 20)
            deps_text2 = dep_path.read_text(encoding="utf-8")
            self.assertIn("hop_mid2.agni", deps_text2)
            self.assertIn("def2.agni", deps_text2)


if __name__ == "__main__":
    unittest.main()
