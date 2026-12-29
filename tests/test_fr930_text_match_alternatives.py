import json
import os
import random
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
AGNI = Path(os.environ.get("AGNI_BIN", ROOT / "build-release" / ("agni.exe" if sys.platform == "win32" else "agni")))


def run_agni(args: list[str], cwd: Path | None = None, input_text: str | None = None, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(AGNI), *args],
        cwd=cwd,
        input=input_text,
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )


class Fr930TextMatchAlternativesTests(unittest.TestCase):
    def build_and_run(self, source: str, opt_level: int | None = None) -> int:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "prog.agni"
            exe = root / ("prog.exe" if os.name == "nt" else "prog")
            src.write_text(source, encoding="utf-8")
            cmd = ["build", str(src), "-o", str(exe)]
            if opt_level is not None:
                cmd.extend(["--release", f"--opt-level={opt_level}"])
            r = run_agni(cmd, cwd=root)
            self.assertEqual(r.returncode, 0, f"build failed (opt={opt_level}):\n{r.stderr}\n{r.stdout}")
            rr = subprocess.run([str(exe)], cwd=root, capture_output=True, text=True, check=False)
            return rr.returncode

    def check_json(self, source: str) -> tuple[int, dict]:
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "prog.agni"
            src.write_text(source, encoding="utf-8")
            r = run_agni(["check", str(src), "--format", "json"])
            return r.returncode, json.loads(r.stdout)

    def test_m01_spec_acceptance_and_single_eval(self) -> None:
        src = """
module examples::text_alternatives;
import std::string::StringView;

fn components(kind: StringView): i32 {
    return match kind {
        "SCALAR" => 1,
        "VEC2" => 2,
        "VEC3" => 3,
        "VEC4" | "MAT2" => 4,
        "MAT3" => 9,
        "MAT4" => 16,
        _ => 0,
    };
}

fn check_single_eval(): i32 {
    var subj_evals = 0;
    var body_evals = 0;
    var pick = fn(n: i32): StringView {
        subj_evals += 1;
        return match n {
            0 => "first",
            1 => "middle",
            2 => "last",
            _ => "other",
        };
    };
    var bump = fn(): i32 {
        body_evals += 1;
        return 1;
    };
    for (i in 0..4) {
        let got = match pick(i) {
            "first" | "middle" | "last" => bump(),
            _ => 0,
        };
        if (i < 3) {
            assert(got == 1);
        } else {
            assert(got == 0);
        }
    }
    assert(subj_evals == 4);
    assert(body_evals == 3);
    return 0;
}

fn main(): i32 {
    assert(components("SCALAR") == 1);
    assert(components("VEC2") == 2);
    assert(components("VEC3") == 3);
    assert(components("VEC4") == 4);
    assert(components("MAT2") == 4);
    assert(components("MAT3") == 9);
    assert(components("MAT4") == 16);
    assert(components("unknown") == 0);
    assert(components("") == 0);
    assert(check_single_eval() == 0);
    return components("VEC4") + components("MAT2")
        + components("MAT4") + components("MAT3")
        + components("VEC3") + components("VEC2")
        + components("SCALAR") + components("VEC3")
        + components("unknown");
}
"""
        self.assertEqual(self.build_and_run(src), 42)
        self.assertEqual(self.build_and_run(src, opt_level=2), 42)

    def test_m02_m03_m04_bytes_empty_raw_nul_prefix_unicode(self) -> None:
        src = '''
module bytes_exact;
import std::string::StringView;

fn classify(s: StringView): i32 {
    return match s {
        "" | "empty_alias" => 1,
        "a\\0b" | "a\\0c" => 2,
        "a|b" | """c|d""" => 3,
        "prefix_0123456789_A" | "prefix_0123456789_B" => 4,
        "Case" | "case " => 5,
        "caf\\u{00E9}" => 6,
        _ => 9,
    };
}

fn main(): i32 {
    assert(classify("") == 1);
    assert(classify("empty_alias") == 1);
    assert(classify("a\\0b") == 2);
    assert(classify("a\\0c") == 2);
    assert(classify("a") == 9);
    assert(classify("a|b") == 3);
    assert(classify("c|d") == 3);
    assert(classify("prefix_0123456789_A") == 4);
    assert(classify("prefix_0123456789_B") == 4);
    assert(classify("prefix_0123456789_C") == 9);
    assert(classify("Case") == 5);
    assert(classify("case ") == 5);
    assert(classify("case") == 9);
    assert(classify("caf\\u{00E9}") == 6);
    // Shorter non-NUL-terminated subslice into a longer backing string:
    let backing = "prefix_0123456789_B_EXTRA";
    let view = backing.slice(0, 19);
    assert(classify(view) == 4);
    return 0;
}
'''
        self.assertEqual(self.build_and_run(src), 0)
        self.assertEqual(self.build_and_run(src, opt_level=2), 0)

    def test_m05_rejections(self) -> None:
        cases = [
            ("dup_same_arm", 'match s { "on" | "on" => 1, _ => 0, }', "E0311"),
            ("dup_cross_arm", 'match s { "on" | "yes" => 1, "yes" => 2, _ => 0, }', "E0311"),
            ("dup_raw_ordinary", 'match s { "a\\\\b" | """a\\b""" => 1, _ => 0, }', "E0311"),
            ("alt_wildcard", 'match s { "on" | _ => 1, _ => 0, }', "E0003"),
            ("wildcard_alt", 'match s { _ | "off" => 1, _ => 0, }', "E0003"),
            ("alt_int", 'match s { "on" | 1 => 1, _ => 0, }', "E0003"),
            ("alt_name", 'match s { "on" | Name => 1, _ => 0, }', "E0003"),
            ("trailing_pipe", 'match s { "on" | => 1, _ => 0, }', "E0003"),
            ("double_pipe", 'match s { "on" | | "off" => 1, _ => 0, }', "E0003"),
            ("alt_byte_str", 'match s { "on" | b"off" => 1, _ => 0, }', "E0003"),
            ("alt_interp_str", 'match s { "on" | $"off" => 1, _ => 0, }', "E0003"),
            ("alt_c_str", 'match s { "on" | c"off" => 1, _ => 0, }', "E0003"),
            ("alt_range", 'match s { "on" | "a".."z" => 1, _ => 0, }', "E0003"),
            ("guard_on_alt", 'match s { "on" | "yes" if true => 1, _ => 0, }', "E0102"),
            ("missing_wildcard", 'match s { "on" | "yes" => 1, }', "E0310"),
            ("arm_after_wildcard", 'match s { _ => 0, "on" | "yes" => 1, }', "E0311"),
        ]
        for name, expr, want_code in cases:
            with self.subTest(case=name):
                src = f"module rej;\nimport std::string::StringView;\nfn f(s: StringView): i32 {{ return {expr}; }}\nfn main() {{}}\n"
                rc, data = self.check_json(src)
                self.assertEqual(rc, 1, f"{name}: expected reject, got {data}")
                codes = [d["code"] for d in data.get("diagnostics", [])]
                self.assertIn(want_code, codes, f"{name}: expected {want_code}, got {data}")
                if want_code == "E0311":
                    d311 = [d for d in data["diagnostics"] if d["code"] == "E0311"][0]
                    self.assertTrue(d311.get("related"), f"{name}: missing related first match span: {d311}")

    def test_m07_m09_generic_const_eval_and_statement_match(self) -> None:
        src = """
module m07_m09;
import std::string::StringView;

const fn tag_of(s: StringView): i32 {
    return match s {
        "a" | "b" | "c" | "d" | "e" => 7,
        "x" | "y" => 11,
        _ => 0,
    };
}

const C_FIRST: i32 = tag_of("a");
const C_LAST: i32 = tag_of("e");
const C_SECOND_ARM: i32 = tag_of("y");
const C_MISS: i32 = tag_of("z");

fn choose<T: Copy>(s: StringView, a: T, b: T): T {
    return match s {
        "left" | "l" => a,
        _ => b,
    };
}

fn main(): i32 {
    static_assert(C_FIRST == 7, "first");
    static_assert(C_LAST == 7, "last");
    static_assert(C_SECOND_ARM == 11, "second");
    static_assert(C_MISS == 0, "miss");
    assert(choose<i32>("l", 10, 20) == 10);
    assert(choose<i32>("r", 10, 20) == 20);
    var side = 0;
    match "hit2" {
        "hit1" | "hit2" => { side = 5; }
        _ => { side = 9; }
    }
    assert(side == 5);
    return 0;
}
"""
        self.assertEqual(self.build_and_run(src), 0)

    def test_m10_formatter_and_incremental_edit(self) -> None:
        src = (
            'module fmt_text;\n\n'
            'import std::string::StringView;\n\n'
            'fn kind(s: StringView): i32 {\n'
            '    return match s {\n'
            '        "VEC4" | "MAT2" | """a|b""" => 4,\n'
            '        _ => 0,\n'
            '    };\n'
            '}\n'
        )
        outs = {}
        for eng in ("agni", "cxx"):
            env = os.environ.copy()
            env["AGNI_FMT_ENGINE"] = eng
            r = run_agni(["fmt", "--stdin", "--stdin-filepath", "fmt_text.agni"], input_text=src, env=env)
            self.assertEqual(r.returncode, 0, f"engine={eng}: {r.stderr}")
            r2 = run_agni(["fmt", "--stdin", "--stdin-filepath", "fmt_text.agni"], input_text=r.stdout, env=env)
            self.assertEqual(r2.returncode, 0)
            self.assertEqual(r.stdout, r2.stdout)
            outs[eng] = r.stdout
        self.assertEqual(outs["agni"], outs["cxx"])

        # Incremental edit: "x" | "y" -> "x" | "z" -> undo
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "src").mkdir()
            (root / "agni.toml").write_text(
                '[package]\nname = "fr930_inc"\nversion = "0.1.0"\nlanguage = "2026"\n',
                encoding="utf-8",
            )
            main_file = root / "src" / "main.agni"

            def write_and_run(alt2: str) -> int:
                main_file.write_text(
                    "module main;\nimport std::string::StringView;\n"
                    f'fn f(s: StringView): i32 {{ return match s {{ "x" | "{alt2}" => 10, _ => 3, }}; }}\n'
                    'fn main(): i32 { return f("y"); }\n',
                    encoding="utf-8",
                )
                rb = run_agni(["build", "--release"], cwd=root)
                self.assertEqual(rb.returncode, 0, rb.stderr + rb.stdout)
                exe_name = "fr930_inc.exe" if sys.platform == "win32" else "fr930_inc"
                exes = [p for p in (root / ".agni").rglob(exe_name) if p.is_file()]
                self.assertTrue(exes, f"missing built exe under {root / '.agni'}")
                rr = subprocess.run([str(exes[0])], cwd=root, capture_output=True, text=True, check=False)
                return rr.returncode

            self.assertEqual(write_and_run("y"), 10)
            self.assertEqual(write_and_run("z"), 3)
            self.assertEqual(write_and_run("y"), 10)

    def test_differential_seeds_930_to_934(self) -> None:
        corpus = [
            "", "a", "b", "ab", "aa", "abc", "abd", "a|b", "x\\0y", "x\\0z",
            "prefix_01", "prefix_02", "prefix_03", "UPPER", "upper", "space ",
        ]
        for seed in range(930, 935):
            rng = random.Random(seed)
            chosen = rng.sample(corpus, rng.randint(4, 12))
            rng.shuffle(chosen)
            groups: list[list[str]] = []
            idx = 0
            while idx < len(chosen):
                size = rng.randint(1, min(4, len(chosen) - idx))
                groups.append(chosen[idx : idx + size])
                idx += size
            arms = []
            checks = []
            for gi, grp in enumerate(groups, start=1):
                pat = " | ".join(f'"{s}"' for s in grp)
                arms.append(f"        {pat} => {gi},")
                for s in grp:
                    checks.append(f'    assert(f("{s}") == {gi});')
            for miss in ("__miss1", "__miss2", "prefix_99"):
                checks.append(f'    assert(f("{miss}") == 0);')
            src = (
                f"module diff_{seed};\nimport std::string::StringView;\n"
                "fn f(s: StringView): i32 {\n    return match s {\n"
                + "\n".join(arms)
                + "\n        _ => 0,\n    };\n}\n"
                "fn main(): i32 {\n"
                + "\n".join(checks)
                + "\n    return 0;\n}\n"
            )
            self.assertEqual(self.build_and_run(src), 0, f"seed={seed}")


if __name__ == "__main__":
    unittest.main()
