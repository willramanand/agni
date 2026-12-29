"""Regression tests for FR-933: editing pub const structs/views in a path dependency must invalidate consumers."""

from __future__ import annotations

import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[1]
AGNI = Path(os.environ.get("AGNI_BIN", REPO_ROOT / "build-release" / ("agni.exe" if sys.platform == "win32" else "agni")))


def _run(cmd: list[str], cwd: Path, env: dict[str, str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, cwd=str(cwd), capture_output=True, text=True, env=env, timeout=180)


class Fr933PubConstCacheTests(unittest.TestCase):
    def setUp(self) -> None:
        if not AGNI.is_file():
            self.skipTest(f"compiler not built: {AGNI}")
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-fr933-"))

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _build_fixture(self) -> tuple[Path, Path, Path, str, str, str]:
        vr = self.tmp / "voxel_render"
        fol = self.tmp / "foliage"
        app = self.tmp / "app"
        for p in (vr, fol, app):
            (p / "src").mkdir(parents=True, exist_ok=True)

        (vr / "agni.toml").write_text('[package]\nname = "voxel_render"\nversion = "0.1.0"\n', encoding="utf-8")
        (vr / "src" / "lib.agni").write_text(
            """module lib;
pub enum Layout: Copy { tuft, spray }
pub struct Growth: Copy {
    pub layout: Layout = .tuft;
    pub needles: f32 = 10.0;
    pub snow: f32 = 0.0;
}
""",
            encoding="utf-8",
        )

        (fol / "agni.toml").write_text(
            '[package]\nname = "foliage"\nversion = "0.1.0"\n[dependencies]\nvoxel_render = { path = "../voxel_render" }\n',
            encoding="utf-8",
        )
        (fol / "src" / "lib.agni").write_text(
            "module lib;\npub import trees::{SPRUCE, SNOWY_SPRUCE, LABEL};\npub import ground::MEADOW_GRASS;\n",
            encoding="utf-8",
        )
        trees_src = """module trees;
import voxel_render::Growth;
import std::string::StringView;
pub const LABEL: StringView = "pine_v1";
pub const SPRUCE: Growth = Growth {
    layout: .spray,
    needles: 36.0,
    ..
};
pub const SNOWY_SPRUCE: Growth = Growth { snow: 0.8, ..SPRUCE };
"""
        ground_src = """module ground;
import voxel_render::Growth;
pub const MEADOW_GRASS: Growth = Growth {
    layout: .tuft,
    needles: 12.0,
    ..
};
"""
        main_src = """module main;
import pictures;
import std::io::stdio as io;
fn main(): i32 {
    let v = pictures::get_vals();
    discard io::println($"VALS={v.0},{v.1},{v.2},{pictures::get_label()}");
    return 0;
}
"""
        (fol / "src" / "trees.agni").write_text(trees_src, encoding="utf-8")
        (fol / "src" / "ground.agni").write_text(ground_src, encoding="utf-8")

        (app / "agni.toml").write_text(
            '[package]\nname = "app"\nversion = "0.1.0"\nentry = "src/main.agni"\n'
            '[dependencies]\nvoxel_render = { path = "../voxel_render" }\nfoliage = { path = "../foliage" }\n',
            encoding="utf-8",
        )
        (app / "src" / "pictures.agni").write_text(
            """module pictures;
import voxel_render::Growth;
import foliage as f;
import std::string::StringView;
struct Leaves { pub near: u32; pub growth: Growth; }
const LEAVES: Leaves[2] = [
    Leaves { near: 1, growth: f::SPRUCE },
    Leaves { near: 2, growth: f::SNOWY_SPRUCE },
];
pub fn get_vals(): (f32, f32, f32) {
    let recipes: (u32, Growth)[1] = [(1, f::MEADOW_GRASS)];
    return (LEAVES[0].growth.needles, LEAVES[1].growth.needles, recipes[0].1.needles);
}
pub fn get_label(): StringView {
    return f::LABEL;
}
""",
            encoding="utf-8",
        )
        (app / "src" / "main.agni").write_text(main_src, encoding="utf-8")
        return fol, app, vr, trees_src, ground_src, main_src

    def test_pub_const_struct_and_view_edits_in_path_dep_invalidate_dev_and_release(self) -> None:
        fol, app, _vr, trees_src, ground_src, main_src = self._build_fixture()
        env = dict(os.environ)
        env["AGNI_NO_DAEMON"] = "1"
        p_fetch = _run([str(AGNI), "fetch"], app, env)
        self.assertEqual(p_fetch.returncode, 0, p_fetch.stdout + p_fetch.stderr)

        for mode_name, extra in [("dev", []), ("release", ["--release"])]:
            # Reset sources before each profile
            (fol / "src" / "trees.agni").write_text(trees_src, encoding="utf-8")
            (fol / "src" / "ground.agni").write_text(ground_src, encoding="utf-8")
            (app / "src" / "main.agni").write_text(main_src, encoding="utf-8")

            r1 = _run([str(AGNI), "build", *extra], app, env)
            self.assertEqual(r1.returncode, 0, f"{mode_name} build 1: {r1.stdout}{r1.stderr}")
            exe = next((app / ".agni" / "build" / mode_name).rglob("app.exe" if sys.platform == "win32" else "app"))
            o1 = _run([str(exe)], app, env).stdout.strip()
            h1 = hashlib.md5(exe.read_bytes()).hexdigest()
            self.assertEqual(o1, "VALS=36.0,36.0,12.0,pine_v1", f"{mode_name} run 1")

            # 1. Edit number in pub const struct SPRUCE (which SNOWY_SPRUCE also inherits via ..SPRUCE)
            t2 = trees_src.replace("36.0", "35.0")
            (fol / "src" / "trees.agni").write_text(t2, encoding="utf-8")
            r2 = _run([str(AGNI), "build", *extra], app, env)
            self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
            self.assertNotIn("(cache hit)", r2.stdout, f"{mode_name} build 2 false cache hit")
            o2 = _run([str(exe)], app, env).stdout.strip()
            h2 = hashlib.md5(exe.read_bytes()).hexdigest()
            self.assertEqual(o2, "VALS=35.0,35.0,12.0,pine_v1", f"{mode_name} run 2")
            self.assertNotEqual(h1, h2)

            # 2. Edit number in pub const struct MEADOW_GRASS in ground.agni
            g2 = ground_src.replace("12.0", "13.0")
            (fol / "src" / "ground.agni").write_text(g2, encoding="utf-8")
            r3 = _run([str(AGNI), "build", *extra], app, env)
            self.assertEqual(r3.returncode, 0, r3.stdout + r3.stderr)
            self.assertNotIn("(cache hit)", r3.stdout, f"{mode_name} build 3 false cache hit")
            o3 = _run([str(exe)], app, env).stdout.strip()
            h3 = hashlib.md5(exe.read_bytes()).hexdigest()
            self.assertEqual(o3, "VALS=35.0,35.0,13.0,pine_v1", f"{mode_name} run 3")
            self.assertNotEqual(h2, h3)

            # 3. Unrelated edit in main.agni so pictures.agni replays its summary (local_hit),
            #    then edit trees.agni again (both number + StringView pub const!) to prove
            #    summary replay preserves m_ConsumedSurfaces across builds!
            (app / "src" / "main.agni").write_text(main_src.replace("VALS=", "OUT="), encoding="utf-8")
            r4 = _run([str(AGNI), "build", *extra], app, env)
            self.assertEqual(r4.returncode, 0, r4.stdout + r4.stderr)
            self.assertEqual(_run([str(exe)], app, env).stdout.strip(), "OUT=35.0,35.0,13.0,pine_v1")

            t3 = t2.replace("35.0", "42.0").replace("pine_v1", "pine_v2")
            (fol / "src" / "trees.agni").write_text(t3, encoding="utf-8")
            r5 = _run([str(AGNI), "build", *extra], app, env)
            self.assertEqual(r5.returncode, 0, r5.stdout + r5.stderr)
            self.assertNotIn("(cache hit)", r5.stdout, f"{mode_name} build 5 post-replay false cache hit")
            o5 = _run([str(exe)], app, env).stdout.strip()
            self.assertEqual(o5, "OUT=42.0,42.0,13.0,pine_v2", f"{mode_name} run 5")


if __name__ == "__main__":
    unittest.main(verbosity=2)
