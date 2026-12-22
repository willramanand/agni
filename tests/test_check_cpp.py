"""scripts/check_cpp.py tidy_files: every failing source is reported, not just the first, and the
gate still fails (h2-6c review row), serially and with a parallel pool (T2, D-T2.1). A fake
clang-tidy fails on sources named `bad*` and leaves one marker file per source it saw.
Usage: test_check_cpp.py WORK [unittest args]"""
import contextlib
import io
import json
import os
from pathlib import Path
import shutil
import sys
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
WORK = Path(sys.argv[1]).resolve()
sys.argv[1:] = sys.argv[2:]
sys.path.insert(0, str(ROOT / "scripts"))
import check_cpp  # noqa: E402

FAKE_TIDY = ("import pathlib, sys\n"
             "source = pathlib.Path(sys.argv[1])\n"
             "pathlib.Path(sys.argv[3]).joinpath('seen-' + source.name).write_text('x')\n"
             "print('diag for ' + source.name)\n"
             "sys.exit(1 if source.name.startswith('bad') else 0)\n")


class TidyFiles(unittest.TestCase):
    def setUp(self):
        shutil.rmtree(WORK, ignore_errors=True)
        (WORK / "src").mkdir(parents=True)
        (WORK / "build").mkdir()
        self.fake = WORK / "fake_tidy.py"
        self.fake.write_text(FAKE_TIDY, encoding="utf-8")

    def tearDown(self):
        shutil.rmtree(WORK, ignore_errors=True)

    def sources(self, names, sizes=None):
        paths = [WORK / "src" / name for name in names]
        for index, path in enumerate(paths):
            path.write_text("int x;\n" * (sizes[index] if sizes else 1), encoding="utf-8")
        return paths

    def tidy(self, names, jobs=1, sizes=None):
        """Runs tidy_files; returns its stdout (the Checking lines + each file's buffered output)."""
        out = io.StringIO()
        try:
            with contextlib.redirect_stdout(out):
                check_cpp.tidy_files([sys.executable, "-I", str(self.fake)], self.sources(names, sizes),
                                     WORK / "build", None, root=WORK, jobs=jobs)
        finally:
            self.output = out.getvalue()
        return self.output

    def seen(self):
        return sorted(path.name[len("seen-"):] for path in (WORK / "build").glob("seen-*"))

    def checking(self):
        return [line[len("Checking src/"):].replace("\\", "/") for line in self.output.splitlines()
                if line.startswith("Checking ")]

    def test_reports_every_failing_file(self):
        names = ["a.cpp", "bad_one.cpp", "b.cpp", "bad_two.cpp", "c.cpp"]
        with self.assertRaises(RuntimeError) as raised:
            self.tidy(names)
        message = str(raised.exception)
        self.assertIn("clang-tidy failed in 2 file(s)", message)
        self.assertIn("src/bad_one.cpp", message)
        self.assertIn("src/bad_two.cpp", message)
        self.assertNotIn("src/a.cpp", message)
        # The run continued past the first failure; equal sizes keep the given order.
        self.assertEqual(self.seen(), sorted(names))
        self.assertEqual(self.checking(), names)

    def test_clean_run_passes(self):
        self.tidy(["a.cpp", "b.cpp"])
        self.assertEqual(self.seen(), ["a.cpp", "b.cpp"])

    def test_parallel_failure_still_fails_naming_every_file(self):
        names = [f"ok{i}.cpp" for i in range(6)] + ["bad_one.cpp", "bad_two.cpp", "bad_three.cpp"]
        with self.assertRaises(RuntimeError) as raised:
            self.tidy(names, jobs=4)
        message = str(raised.exception)
        self.assertIn("clang-tidy failed in 3 file(s)", message)
        for name in ("bad_one.cpp", "bad_two.cpp", "bad_three.cpp"):
            self.assertIn(f"src/{name}", message)
        self.assertNotIn("ok0.cpp", message)
        self.assertEqual(self.seen(), sorted(names))
        self.assertEqual(sorted(self.checking()), sorted(names))

    def test_parallel_largest_first_output_whole_per_file(self):
        names = ["small.cpp", "huge.cpp", "mid.cpp"]
        self.tidy(names, jobs=3, sizes=[1, 50, 10])
        self.assertEqual(self.checking(), ["huge.cpp", "mid.cpp", "small.cpp"])
        # Each file's own output follows its Checking line (buffered, never interleaved).
        lines = self.output.splitlines()
        for name in names:
            at = lines.index(f"Checking {Path('src') / name}")
            self.assertEqual(lines[at + 1], f"diag for {name}")

    def multi_config(self):
        build = WORK / "build"
        (build / "CMakeCache.txt").write_text(
            "CMAKE_CONFIGURATION_TYPES:STRING=Debug;Release;RelWithDebInfo\n", encoding="utf-8")
        for name in ("config.hpp", "natvis.inc", "runtime_objects.inc", "formatter/Debug/agni_fmt.h",
                     "formatter/Release/agni_fmt.h", "formatter/RelWithDebInfo/agni_fmt.h"):
            path = build / "generated" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.touch()
        existing = build / "generated/Debug/build_id.hpp"
        existing.parent.mkdir(parents=True)
        existing.touch()
        return build

    def test_generates_missing_configurations(self):
        build = self.multi_config()

        def generate(command, cwd):
            self.assertEqual(command, ["cmake", "--build", str(build), "--target",
                                       "generated/Release/build_id.hpp", "generated/RelWithDebInfo/build_id.hpp"])
            for name in command[4:]:
                (build / name).parent.mkdir(parents=True)
                (build / name).touch()
            return check_cpp.subprocess.CompletedProcess(command, 0)

        with mock.patch.object(check_cpp.shutil, "which", return_value="cmake"), \
                mock.patch.object(check_cpp.subprocess, "run", side_effect=generate) as run:
            check_cpp.ensure_generated(build)
            # The CMake tidy and quality targets prepare every header. A nested
            # invocation would run a second build inside the first one.
            check_cpp.ensure_generated(build)
            run.assert_called_once()

    def test_config_filters_database_and_generated_headers(self):
        build = self.multi_config()
        commands = [{"directory": str(build), "file": "../src/a.cc", "command": "clang++ -c ../src/a.cc",
                     "output": f"CMakeFiles/mod.dir/{cfg}/src/a.cc.obj"} for cfg in ("Debug", "Release")]
        (build / "compile_commands.json").write_text(json.dumps(commands), encoding="utf-8")
        (build / "generated/formatter/Release/agni_fmt.h").unlink()
        with self.assertRaisesRegex(RuntimeError, "quality-inputs"):
            check_cpp.ensure_generated(build)
        self.assertIn("generated/formatter/Debug/agni_fmt.h", check_cpp.ensure_generated(build, "Debug"))
        cache = check_cpp.cmake_cache(build)
        with check_cpp.compile_database(build, cache, "Debug") as (directory, selected):
            self.assertEqual(selected, commands[:1])
            data = (directory / "compile_commands.json").read_text(encoding="utf-8")
            self.assertEqual(json.loads(data), selected)
        self.assertFalse(directory.exists())
        with self.assertRaisesRegex(RuntimeError, "no compile commands"):
            with check_cpp.compile_database(build, cache, "RelWithDebInfo"):
                self.fail("unexpected command selection")

    def test_registration_reports_repeated_targets_and_rejects_gaps(self):
        with self.assertRaisesRegex(RuntimeError, "no C[+][+] sources"):
            check_cpp.inventory(WORK)
        sources = self.sources(["a.cpp", "b.cc"])
        commands = [{"directory": str(WORK / "build"), "file": name}
                    for name in ("../src/a.cpp", str(sources[0]), "../src/b.cc")]
        report = {}
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(check_cpp.registered_sources(sources, commands, report, WORK), sources)
            self.assertEqual(report["compile_commands"], {"src/a.cpp": 2, "src/b.cc": 1})
            with self.assertRaisesRegex(RuntimeError, "duplicate source"):
                check_cpp.registered_sources(sources * 2, commands, report, WORK)
            with self.assertRaisesRegex(RuntimeError, "differs"):
                check_cpp.registered_sources(sources, commands[:1], report, WORK)
            self.assertEqual(report["missing_commands"], ["src/b.cc"])
            with self.assertRaisesRegex(RuntimeError, "differs"):
                check_cpp.registered_sources(sources[:1], commands, report, WORK)
            self.assertEqual(report["stale_commands"], ["src/b.cc"])

    def test_report_records_selection_and_failure(self):
        build = self.multi_config()
        sources = self.sources(["a.cc", "b.cpp"])
        commands = [{"directory": str(build), "file": str(path), "command": f"clang++ -c {path}",
                     "output": f"CMakeFiles/mod.dir/Debug/src/{path.name}.obj"} for path in sources]
        (build / "compile_commands.json").write_text(json.dumps(commands), encoding="utf-8")
        output = WORK / "coverage.json"
        argv = ["check_cpp.py", "--build-dir", str(build), "--config", "Debug",
                "--coverage-report", str(output), "--tidy-only", "--changed-since", "HEAD"]
        with mock.patch.object(check_cpp, "ROOT", WORK), mock.patch.object(sys, "argv", argv), \
                mock.patch.object(check_cpp, "find_tool", return_value="clang-tidy"), \
                mock.patch.object(check_cpp, "run"), mock.patch.object(check_cpp, "tidy_files") as tidy, \
                mock.patch.object(check_cpp, "changed_paths", return_value={"src/b.cpp"}), \
                contextlib.redirect_stdout(io.StringIO()):
            (build / "generated/identity-inputs.txt").write_text("src/a.cc\n", encoding="utf-8")
            check_cpp.main()
            report = json.loads(output.read_text(encoding="utf-8"))
            self.assertTrue(report["passed"])
            self.assertEqual(report["tidy_selected"], ["src/b.cpp"])
            self.assertEqual(tidy.call_args.args[1], sources[1:])
            self.assertEqual(report["compile_commands"], {"src/a.cc": 1, "src/b.cpp": 1})
            tidy.side_effect = RuntimeError("diagnostic")
            with self.assertRaisesRegex(RuntimeError, "diagnostic"):
                check_cpp.main()
            self.assertFalse(json.loads(output.read_text(encoding="utf-8"))["passed"])

    def test_default_jobs_env(self):
        old = check_cpp.os.environ.get("AGNI_TIDY_JOBS")
        try:
            check_cpp.os.environ["AGNI_TIDY_JOBS"] = "3"
            self.assertEqual(check_cpp.default_tidy_jobs(), 3)
            check_cpp.os.environ["AGNI_TIDY_JOBS"] = "0"
            with self.assertRaises(RuntimeError):
                check_cpp.default_tidy_jobs()
            del check_cpp.os.environ["AGNI_TIDY_JOBS"]
            self.assertGreaterEqual(check_cpp.default_tidy_jobs(), 1)
        finally:
            if old is None:
                check_cpp.os.environ.pop("AGNI_TIDY_JOBS", None)
            else:
                check_cpp.os.environ["AGNI_TIDY_JOBS"] = old


class ChangedScope(unittest.TestCase):
    """changed_scope (step / pre-push tidy scope): a build-flag change anywhere (nested CMakeLists.txt,
    any *.cmake) widens the scope to every source; a plain source change keeps it to that source."""

    def setUp(self):
        self._saved_git_env = {k: os.environ.pop(k) for k in list(os.environ) if k.startswith("GIT_")}
        shutil.rmtree(WORK, ignore_errors=True)
        for name in ("src/a.cpp", "src/b.cpp", "scripts/flags.cmake", "tools/x/CMakeLists.txt", "docs/x.md"):
            (WORK / name).parent.mkdir(parents=True, exist_ok=True)
            (WORK / name).write_text("// v1\n", encoding="utf-8")
        self.git("init", "-q")
        self.git("add", "-A")
        self.git("-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "-m", "base")
        self.base = self.git("rev-parse", "HEAD").strip()
        self.sources = [WORK / "src" / "a.cpp", WORK / "src" / "b.cpp"]

    def tearDown(self):
        shutil.rmtree(WORK, ignore_errors=True)
        os.environ.update(self._saved_git_env)

    def git(self, *args):
        return check_cpp.subprocess.check_output(["git", *args], cwd=WORK, text=True)

    def scope_after(self, name):
        (WORK / name).write_text("// v2\n", encoding="utf-8")
        with contextlib.redirect_stdout(io.StringIO()):
            return check_cpp.changed_scope(self.sources, self.base, root=WORK)

    def fixture(self, files):
        for name, contents in files.items():
            path = WORK / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(contents + "\n", encoding="utf-8")
            if path.suffix in (".cc", ".cpp") and path not in self.sources:
                self.sources.append(path)
        self.git("add", "-A")
        self.git("-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "-m", "fixture")
        self.base = self.git("rev-parse", "HEAD").strip()

    def test_nested_textual_includes_across_mixed_sources(self):
        self.fixture({
            "src/a.cpp": '#include "detail/api.hpp"',
            "tests/nested/a.cc": '#include <detail/api.hpp>',
            "src/detail/api.hpp": '#include "rows.inc"',
            "src/detail/rows.inc": '#include "../table.def"',
            "src/table.def": '#include "detail/api.hpp"',
        })
        for name in ("src/table.def", "src/detail/rows.inc", "src/detail/api.hpp"):
            with self.subTest(name=name):
                self.assertEqual(self.scope_after(name), [self.sources[0], self.sources[2]])
                self.git("restore", name)
        self.assertEqual(self.scope_after("tests/nested/a.cc"), [self.sources[2]])

    def test_quoted_local_include_shadows_source_root(self):
        self.fixture({
            "src/a.cpp": '#include "layout.h"',
            "src/b.cpp": '#include "sub/view.h"',
            "src/layout.h": "",
            "src/sub/view.h": '#include "layout.h"',
            "src/sub/layout.h": "",
        })
        self.assertEqual(self.scope_after("src/sub/layout.h"), [self.sources[1]])
        self.git("restore", "src/sub/layout.h")
        self.assertEqual(self.scope_after("src/layout.h"), [self.sources[0]])

    def test_untracked_non_ascii_path(self):
        self.fixture({"src/a.cpp": '#include "détail input.inc"'})
        self.assertEqual(self.scope_after("src/détail input.inc"), [self.sources[0]])

    def test_generated_template(self):
        self.fixture({"src/a.cpp": '#include "config.hpp"', "src/config.hpp.in": "",
                      "src/b.cpp": '#include "info/version.h"', "src/info/version.h.in": ""})
        self.assertEqual(self.scope_after("src/config.hpp.in"), [self.sources[0]])
        self.git("restore", "src/config.hpp.in")
        self.assertEqual(self.scope_after("src/info/version.h.in"), [self.sources[1]])

    def test_generated_table_producer(self):
        self.fixture({"src/a.cpp": '#include "language/feature_inventory.inc"', "src/language/feature_inventory.inc": ""})
        self.assertEqual(self.scope_after("features.toml"), [self.sources[0]])

    def test_generated_intrinsics_recheck_both_consumers(self):
        self.fixture({"src/a.cpp": '#include "target/arch_intrinsics.inc"',
                      "src/b.cpp": '#include "target/arch_intrinsics_aarch64.inc"',
                      "src/target/arch_intrinsics.inc": "",
                      "src/target/arch_intrinsics_aarch64.inc": "",
                      "src/other.cc": ""})
        self.assertEqual(self.scope_after("scripts/gen_arch_intrinsics.py"), self.sources[:2])

    def test_template_has_its_own_dependency(self):
        self.fixture({"src/a.cpp": '#include "config.hpp"', "src/config.hpp.in": '#include "value.inc"',
                      "src/value.inc": ""})
        self.assertEqual(self.scope_after("src/value.inc"), [self.sources[0]])

    def test_comments_are_preprocessor_whitespace(self):
        self.fixture({"src/a.cpp": '/* test */ #include "value.inc"',
                      "src/b.cpp": '#/**/include "value.inc"', "src/value.inc": ""})
        self.assertEqual(self.scope_after("src/value.inc"), self.sources)

    def test_build_generated_consumers(self):
        self.fixture({"src/a.cpp": '#include "build_id.hpp"',
                      "src/b.cpp": '#include "agni_fmt.h"',
                      "src/nested/embed.cc": '#include "runtime_objects.inc"\n#include "natvis.inc"',
                      "runtime/panic.c": "", "runtime/debug/agni.natvis": "", "tools/fmt/lib.agni": "",
                      "stdlib/io.agni": "", "build/generated/identity-inputs.txt":
                          "runtime/panic.c\nruntime/debug/agni.natvis\ntools/fmt/lib.agni"})
        a, b, embed = self.sources
        for name, expected in (("runtime/panic.c", [a, embed]), ("runtime/debug/agni.natvis", [a, embed]),
                               ("tools/fmt/lib.agni", [a, b]), ("stdlib/io.agni", [b])):
            with self.subTest(name=name), contextlib.redirect_stdout(io.StringIO()):
                (WORK / name).write_text("// v2\n", encoding="utf-8")
                self.assertEqual(check_cpp.changed_scope(self.sources, self.base, root=WORK,
                                                         build=WORK / "build"), expected)
                self.git("restore", name)

    def test_new_nested_tidy_rules_are_global(self):
        self.assertEqual(self.scope_after("src/.clang-tidy"), self.sources)

    def test_committed_gate_rejects_local_module_and_profile_edits(self):
        self.fixture({"cmake/Quality.cmake": "", "STYLE_GUIDE.md": "",
                      ".github/workflows/release.yml": "", "scripts/package_release.py": ""})
        with mock.patch.object(check_cpp, "ROOT", WORK), \
                mock.patch.object(sys, "argv", ["check_cpp.py", "--require-committed", "--tidy-only"]):
            for name in ("cmake/Quality.cmake", "STYLE_GUIDE.md",
                         "scripts/check_host_standard.py", "tools/x/new.cmake",
                         ".github/workflows/release.yml", "scripts/package_release.py"):
                with self.subTest(name=name):
                    path = WORK / name
                    tracked = path.exists()
                    path.write_text("local\n", encoding="utf-8")
                    with self.assertRaisesRegex(RuntimeError, "before pushing"):
                        check_cpp.main()
                    if tracked:
                        self.git("restore", name)
                    else:
                        path.unlink()

    def test_incomplete_include_graph_widens_scope(self):
        self.fixture({"src/a.cpp": '#include HEADER', "src/input.def": ""})
        self.assertEqual(self.scope_after("src/input.def"), self.sources)

    def test_moved_header_widens_scope(self):
        self.fixture({"src/a.cpp": '#include "old.h"', "src/old.h": ""})
        self.git("mv", "src/old.h", "docs/new.h")
        self.assertEqual(self.scope_after("docs/x.md"), self.sources)

    def test_empty_inventory_is_an_error(self):
        with self.assertRaisesRegex(RuntimeError, "no C[+][+] sources"):
            check_cpp.changed_scope([], self.base, root=WORK)

    def test_host_manifest_is_global(self):
        self.fixture({"src/a.cpp": "", "src/b.cc": "", "cmake/HostToolchains.json": "{}"})
        self.assertEqual(self.scope_after("cmake/HostToolchains.json"), self.sources)

    def test_cmake_module_is_global(self):
        self.assertEqual(self.scope_after("scripts/flags.cmake"), self.sources)

    def test_nested_cmakelists_is_global(self):
        self.assertEqual(self.scope_after("tools/x/CMakeLists.txt"), self.sources)

    def test_source_change_stays_scoped(self):
        self.assertEqual(self.scope_after("src/a.cpp"), [WORK / "src" / "a.cpp"])

    def test_unrelated_change_selects_nothing(self):
        self.assertEqual(self.scope_after("docs/x.md"), [])

    def test_global_tidy_input_excludes_test_cmake_and_pre_push_hook(self):
        self.assertTrue(check_cpp.global_tidy_input("cmake/tests/Fast.cmake"))
        self.assertFalse(check_cpp.global_tidy_input("cmake/tests/Fast.cmake", direct_only=True))
        self.assertTrue(check_cpp.global_tidy_input("scripts/check_cpp.py"))
        self.assertFalse(check_cpp.global_tidy_input("scripts/check_cpp.py", direct_only=True))
        self.assertTrue(check_cpp.global_tidy_input("scripts/check-cpp.ps1"))
        self.assertFalse(check_cpp.global_tidy_input("scripts/check-cpp.ps1", direct_only=True))
        self.assertFalse(check_cpp.global_tidy_input(".githooks/pre-push"))
        self.assertFalse(check_cpp.global_tidy_input(".githooks/pre-push", direct_only=True))
        self.assertTrue(check_cpp.global_tidy_input("CMakeLists.txt"))
        self.assertTrue(check_cpp.global_tidy_input("CMakeLists.txt", direct_only=True))
        self.assertTrue(check_cpp.global_tidy_input(".clang-tidy"))
        self.assertTrue(check_cpp.global_tidy_input(".clang-tidy", direct_only=True))

    def test_direct_only_skips_header_fan_out_and_keeps_direct_sources(self):
        self.fixture({
            "src/a.cpp": '#include "shared.hpp"',
            "src/b.cpp": '#include "shared.hpp"',
            "src/shared.hpp": "",
            "cmake/tests/Fast.cmake": "",
            "scripts/check_cpp.py": "",
        })
        (WORK / "src/shared.hpp").write_text("// changed\n", encoding="utf-8")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            picked = check_cpp.changed_scope(self.sources, self.base, root=WORK, direct_only=True)
        self.assertEqual(picked, [])
        self.assertIn("direct changes since", out.getvalue())

        (WORK / "src/a.cpp").write_text("// changed\n", encoding="utf-8")
        with contextlib.redirect_stdout(io.StringIO()):
            picked = check_cpp.changed_scope(self.sources, self.base, root=WORK, direct_only=True)
        self.assertEqual(picked, [WORK / "src" / "a.cpp"])

        # Real global tidy inputs still widen even under --direct-only.
        (WORK / "tools/x/CMakeLists.txt").write_text("# changed\n", encoding="utf-8")
        with contextlib.redirect_stdout(io.StringIO()):
            picked = check_cpp.changed_scope(self.sources, self.base, root=WORK, direct_only=True)
        self.assertEqual(picked, self.sources)

        # Editing cmake/tests/Fast.cmake or scripts/check_cpp.py does not force full tidy under direct_only,
        # but still widens in full mode (direct_only=False).
        self.git("restore", "src/shared.hpp", "src/a.cpp", "tools/x/CMakeLists.txt")
        for name in ("cmake/tests/Fast.cmake", "scripts/check_cpp.py"):
            (WORK / name).write_text("# changed\n", encoding="utf-8")
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(check_cpp.changed_scope(self.sources, self.base, root=WORK, direct_only=True), [])
                self.assertEqual(check_cpp.changed_scope(self.sources, self.base, root=WORK, direct_only=False),
                                 self.sources)
            self.git("restore", name)


class Sharding(unittest.TestCase):
    """parse_shard, shard_sources, and --shard CLI/report integration."""

    def setUp(self):
        shutil.rmtree(WORK, ignore_errors=True)
        (WORK / "src").mkdir(parents=True)

    def tearDown(self):
        shutil.rmtree(WORK, ignore_errors=True)

    def make_sources(self, specs):
        paths = []
        for name, size in specs:
            path = WORK / "src" / name
            path.write_bytes(b"a" * size)
            paths.append(path)
        return paths

    def test_parse_shard_valid_and_invalid(self):
        for spec, expected in (("0/4", (0, 4)), ("3/4", (3, 4)), ("0/1", (0, 1)), ("10/12", (10, 12))):
            with self.subTest(spec=spec):
                self.assertEqual(check_cpp.parse_shard(spec), expected)
        for spec in ("bad", "-1/4", "4/4", "0/0", "0/-1", "1/2/3", "0/ 4", "+0/4", ""):
            with self.subTest(spec=spec), self.assertRaises(ValueError):
                check_cpp.parse_shard(spec)

    def test_shard_sources_lpt_balance_and_disjoint_union(self):
        specs = [
            ("s100.cpp", 100), ("s90.cpp", 90), ("s80.cpp", 80), ("s70.cpp", 70),
            ("t1.cpp", 10), ("t2.cpp", 10), ("t3.cpp", 10), ("t4.cpp", 10),
        ]
        sources = self.make_sources(specs)
        shards = [check_cpp.shard_sources(sources, idx, 4) for idx in range(4)]
        # Disjoint exact union across all shards.
        flattened = [path for shard in shards for path in shard]
        self.assertEqual(len(flattened), len(sources))
        self.assertEqual(set(flattened), set(sources))
        # Exact deterministic LPT assignment (tie-break by smallest shard index).
        names_per_shard = [[path.name for path in shard] for shard in shards]
        self.assertEqual(names_per_shard, [
            ["s100.cpp"],
            ["s90.cpp", "t4.cpp"],
            ["s80.cpp", "t2.cpp"],
            ["s70.cpp", "t1.cpp", "t3.cpp"],
        ])
        loads = [sum(path.stat().st_size for path in shard) for shard in shards]
        self.assertEqual(loads, [100, 100, 90, 90])
        # Input order independence.
        reversed_shards = [check_cpp.shard_sources(list(reversed(sources)), idx, 4) for idx in range(4)]
        self.assertEqual(reversed_shards, shards)

    def test_shard_sources_fewer_sources_than_shards_and_empty(self):
        sources = self.make_sources([("small.cpp", 10), ("large.cpp", 50)])
        shards = [check_cpp.shard_sources(sources, idx, 4) for idx in range(4)]
        self.assertEqual([[path.name for path in shard] for shard in shards],
                         [["large.cpp"], ["small.cpp"], [], []])
        self.assertEqual([check_cpp.shard_sources([], idx, 3) for idx in range(3)], [[], [], []])
        with self.assertRaises(ValueError):
            check_cpp.shard_sources(sources, 0, 0)
        with self.assertRaises(ValueError):
            check_cpp.shard_sources(sources, 4, 4)

    def test_cli_shard_report_and_invalid_flag(self):
        build = WORK / "build"
        build.mkdir()
        (build / "CMakeCache.txt").write_text("CMAKE_BUILD_TYPE:STRING=Release\n", encoding="utf-8")
        for name in ("config.hpp", "natvis.inc", "runtime_objects.inc", "build_id.hpp", "formatter/Release/agni_fmt.h"):
            path = build / "generated" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.touch()
        sources = self.make_sources([("a.cpp", 10), ("b.cpp", 50), ("c.cpp", 40)])
        commands = [{"directory": str(build), "file": str(path), "command": f"clang++ -c {path}"}
                    for path in sources]
        (build / "compile_commands.json").write_text(json.dumps(commands), encoding="utf-8")
        output = WORK / "coverage.json"
        argv = ["check_cpp.py", "--build-dir", str(build), "--coverage-report", str(output),
                "--tidy-only", "--shard", "0/2"]
        out = io.StringIO()
        with mock.patch.object(check_cpp, "ROOT", WORK), mock.patch.object(sys, "argv", argv), \
                mock.patch.object(check_cpp, "find_tool", return_value="clang-tidy"), \
                mock.patch.object(check_cpp, "run"), mock.patch.object(check_cpp, "tidy_files") as tidy, \
                contextlib.redirect_stdout(out):
            check_cpp.main()
        report = json.loads(output.read_text(encoding="utf-8"))
        self.assertTrue(report["passed"])
        self.assertEqual(report["shard"], {"index": 0, "total": 2})
        self.assertEqual(report["tidy_selected"], ["src/b.cpp"])
        self.assertEqual(tidy.call_args.args[1], [WORK / "src/b.cpp"])
        self.assertIn("clang-tidy shard 0/2: 1 of 3 sources", out.getvalue())

        # Omitting --shard preserves report schema without a "shard" key.
        argv_no_shard = ["check_cpp.py", "--build-dir", str(build), "--coverage-report", str(output),
                         "--tidy-only"]
        with mock.patch.object(check_cpp, "ROOT", WORK), mock.patch.object(sys, "argv", argv_no_shard), \
                mock.patch.object(check_cpp, "find_tool", return_value="clang-tidy"), \
                mock.patch.object(check_cpp, "run"), mock.patch.object(check_cpp, "tidy_files"), \
                contextlib.redirect_stdout(io.StringIO()):
            check_cpp.main()
        self.assertNotIn("shard", json.loads(output.read_text(encoding="utf-8")))

        # Invalid --shard exits via parser.error (exit code 2).
        with mock.patch.object(sys, "argv", ["check_cpp.py", "--shard", "bad"]), \
                contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as exited:
            check_cpp.main()
        self.assertEqual(exited.exception.code, 2)


if __name__ == "__main__":
    unittest.main()
