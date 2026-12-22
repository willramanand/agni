"""Regression tests for Kiln Batch 2 P4 `agni doc` items 31 (FR-85) and 32 (FR-86)."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def _default_compiler() -> Path:
    exe = "agni.exe" if os.name == "nt" else "agni"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
    COMPILER = Path(sys.argv.pop(1)).resolve()
else:
    COMPILER = _default_compiler()


class KilnBatch2DocTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="kiln-batch2-doc-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            AGNI_INTERNAL_SINK_CHECK="",
            AGNI_INTERNAL_BORROW_SMALL="",
        )
        self.env.pop("AGNI_DAEMON", None)

    def write_source(self, name: str, text: str) -> Path:
        path = self.root / name
        path.write_text(text, encoding="utf-8")
        return path

    def run_agni(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(COMPILER), *args],
            capture_output=True,
            text=True,
            env=self.env,
            timeout=60,
        )

    def doc_items(self, source: Path) -> dict[str, dict]:
        result = self.run_agni("doc", str(source), "--format", "json")
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        data = json.loads(result.stdout)
        return {item["id"]: item for item in data["modules"][0]["items"]}

    def doc_check_codes(self, source: Path) -> tuple[int, list[str]]:
        result = self.run_agni("check", str(source), "--doc-check", "--format", "json")
        data = json.loads(result.stdout)
        return result.returncode, [d["code"] for d in data["diagnostics"]]

    def test_fr85_free_text_fails_accepted_on_enum_error(self):
        source = self.write_source(
            "fr85.agni",
            """module main;

/// Read failure.
pub enum ReadError {
    missing,
}

/// Reads a number.
///
/// @fails missing There is no number.
pub fn accepted(): u32 fails ReadError {
    return err(.missing);
}

/// Reads a number.
///
/// @fails Returns an error when there is no number.
pub fn refused(): u32 fails ReadError {
    return err(.missing);
}

fn main() {}
""",
        )
        rc, codes = self.doc_check_codes(source)
        self.assertEqual((rc, codes), (0, []))
        items = self.doc_items(source)
        self.assertIn("main::accepted", items)
        self.assertIn("main::refused", items)

    def test_fr85_negative_cases_still_error(self):
        infallible = self.write_source(
            "fr85_infallible.agni",
            """module main;

/// Does not fail.
///
/// @fails Returns an error even though it cannot fail.
pub fn plain(): u32 {
    return 1;
}

fn main() {}
""",
        )
        rc, codes = self.doc_check_codes(infallible)
        self.assertEqual((rc, codes), (1, ["E0704"]))

        typo = self.write_source(
            "fr85_typo.agni",
            """module main;

/// Read failure.
pub enum ReadError {
    missing,
}

/// Reads a number.
///
/// @fails mising Typo in case name.
pub fn bad(): u32 fails ReadError {
    return err(.missing);
}

fn main() {}
""",
        )
        rc, codes = self.doc_check_codes(typo)
        self.assertEqual(rc, 1)
        self.assertEqual(sorted(codes), ["E0704", "W0706"])

        duplicate = self.write_source(
            "fr85_dup.agni",
            """module main;

/// Read failure.
pub enum ReadError {
    missing,
}

/// Reads a number.
///
/// @fails Returns an error when empty.
/// @fails Reports another failure sentence.
pub fn dup(): u32 fails ReadError {
    return err(.missing);
}

fn main() {}
""",
        )
        rc, codes = self.doc_check_codes(duplicate)
        self.assertEqual((rc, codes), (1, ["E0704"]))

    def test_fr86_visibility_and_annotated_signatures(self):
        source = self.write_source(
            "fr86.agni",
            """module main;

/// Only for the package.
pub(pkg) fn plain(): u32 {
    return 1;
}

/// Only for the package.
@codegen::inline
pub(pkg) fn annotated(): u32 {
    return 2;
}

/// For everyone.
@codegen::inline
pub fn exported(): u32 {
    return 3;
}

/// Stacked annotations.
@target::os("windows")
@codegen::inline
pub fn stacked_win(x: u32): u32 {
    return x;
}

/// Stacked annotations.
@target::os("linux")
@codegen::inline
pub fn stacked_linux(x: u32): u32 {
    return x;
}

/// Package constant.
pub(pkg) const PKG_CONST: u32 = 7;

/// Package alias.
pub(pkg) type PkgAlias = u32;

/// Package global.
pub(pkg) static PKG_GLOBAL: u32 = 9;

/// Public struct with mixed field visibility.
pub struct Mixed {
    /// Open field.
    pub open: u32;
    /// Package field.
    pub(pkg) inner: u32;
    /// Private field.
    hidden: u32;
}

/// Package struct.
pub(pkg) struct PkgStruct {
    /// Bounded by enclosing struct.
    pub value: u32;
}

/// Package enum.
pub(pkg) enum PkgEnum {
    /// Variant inherits enum visibility.
    only,
}

/// Package interface.
pub(pkg) interface PkgIface {
    /// Requirement inherits interface visibility.
    fn ping(): u32;
}

/// Private helper.
fn secret(): u32 {
    return 0;
}

fn main() {}
""",
        )
        items = self.doc_items(source)
        self.assertEqual(items["main::plain"]["visibility"], "pub(pkg)")
        self.assertEqual(items["main::plain"]["signature"], "pub(pkg) fn plain(): u32")

        self.assertEqual(items["main::annotated"]["visibility"], "pub(pkg)")
        self.assertEqual(items["main::annotated"]["signature"], "pub(pkg) fn annotated(): u32")

        self.assertEqual(items["main::exported"]["visibility"], "pub")
        self.assertEqual(items["main::exported"]["signature"], "pub fn exported(): u32")

        stacked_id = "main::stacked_win" if os.name == "nt" else "main::stacked_linux"
        stacked_name = "stacked_win" if os.name == "nt" else "stacked_linux"
        self.assertEqual(items[stacked_id]["visibility"], "pub")
        self.assertEqual(items[stacked_id]["signature"], f"pub fn {stacked_name}(x: u32): u32")

        self.assertEqual(items["main::PKG_CONST"]["visibility"], "pub(pkg)")
        self.assertEqual(items["main::PkgAlias"]["visibility"], "pub(pkg)")
        self.assertEqual(items["main::PKG_GLOBAL"]["visibility"], "pub(pkg)")

        self.assertEqual(items["main::Mixed"]["visibility"], "pub")
        self.assertEqual(items["main::Mixed.open"]["visibility"], "pub")
        self.assertEqual(items["main::Mixed.inner"]["visibility"], "pub(pkg)")
        self.assertEqual(items["main::Mixed.hidden"]["visibility"], "private")

        self.assertEqual(items["main::PkgStruct"]["visibility"], "pub(pkg)")
        self.assertEqual(items["main::PkgStruct.value"]["visibility"], "pub(pkg)")

        self.assertEqual(items["main::PkgEnum"]["visibility"], "pub(pkg)")
        self.assertEqual(items["main::PkgEnum.only"]["visibility"], "pub(pkg)")

        self.assertEqual(items["main::PkgIface"]["visibility"], "pub(pkg)")
        self.assertEqual(items["main::PkgIface.ping"]["visibility"], "pub(pkg)")

        self.assertEqual(items["main::secret"]["visibility"], "private")

    def test_fr86_user_annotation_brace_skipped_in_signature(self):
        source = self.write_source(
            "fr86_user_ann.agni",
            """module sample;

@meta::annotation("fn")
struct Mark {
    pub count: i32 = 1;
}

/// Annotated function.
@sample::Mark { count: 2 }
pub fn marked(x: i32): i32 {
    return x;
}

fn main() {}
""",
        )
        items = self.doc_items(source)
        self.assertEqual(items["sample::marked"]["visibility"], "pub")
        self.assertEqual(items["sample::marked"]["signature"], "pub fn marked(x: i32): i32")


if __name__ == "__main__":
    unittest.main()
