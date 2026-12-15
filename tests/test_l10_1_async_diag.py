"""L10.1 / D6.9 tests: E0901 for async in interfaces, async closures, async gen, and recursion workaround hint."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

TESTS_DIR = Path(__file__).resolve().parent
ROOT_DIR = TESTS_DIR.parent
sys.path.insert(0, str(TESTS_DIR))
from schema_check import validate  # noqa: E402

SCHEMA = json.loads((ROOT_DIR / "docs" / "diagnostics-1.2.schema.json").read_text(encoding="utf-8"))
COMPILER = Path(sys.argv[1]).resolve(strict=True)
WORK_ARG = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None


class AsyncDiagnosticsL101Tests(unittest.TestCase):
    def setUp(self):
        if WORK_ARG is not None:
            WORK_ARG.mkdir(parents=True, exist_ok=True)
            td = tempfile.TemporaryDirectory(prefix="l10_1-", dir=WORK_ARG)
        else:
            td = tempfile.TemporaryDirectory(prefix="l10_1-")
        self.addCleanup(td.cleanup)
        self.root = Path(td.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
        )
        self.env.pop("CRUX_DAEMON", None)

    def check_src(self, source_text):
        src = self.root / "main.agni"
        src.write_text(source_text, encoding="utf-8")
        r_json = subprocess.run(
            [str(COMPILER), "check", str(src), "--format", "json", "--diagnostics-version", "1.2"],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=60,
        )
        r_human = subprocess.run(
            [str(COMPILER), "check", str(src)],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=60,
        )
        payload = json.loads(r_json.stdout)
        validate(payload, SCHEMA)
        return r_json.returncode, payload, r_human.stderr

    def test_p03_async_fn_in_interface(self):
        # Signature-only, default-body, and unsafe async fn inside interfaces work (with std::task);
        # async gen inside interfaces still emits E0901 (not E0003).
        accepted = [
            (
                "module main;\nimport std::task;\n"
                "pub interface AsyncService {\n"
                "    async fn handle(self: &Self, req: i32): i32;\n"
                "}\n"
                "fn after_ok(): i32 { return 1; }\n"
                "fn main(): void {}\n",
                "async fn",
            ),
            (
                "module main;\nimport std::task;\n"
                "async fn helper(x: i32): i32 { return x + 1; }\n"
                "pub interface AsyncDefault {\n"
                "    async fn handle(self: &Self, req: i32): i32 {\n"
                "        return await helper(req);\n"
                "    }\n"
                "}\n"
                "fn main(): void {}\n",
                "async fn default",
            ),
            (
                "module main;\nimport std::task;\n"
                "pub interface AsyncUnsafe {\n"
                "    unsafe async fn step(self: &Self): i32;\n"
                "}\n"
                "fn main(): void {}\n",
                "unsafe async fn",
            ),
        ]
        for src, label in accepted:
            with self.subTest(label=label):
                rc, payload, _ = self.check_src(src)
                self.assertEqual(rc, 0, payload)

        deferred = [
            (
                "module main;\n"
                "pub interface AsyncStream {\n"
                "    async gen fn next_item(self: &Self): i32;\n"
                "}\n"
                "fn main(): void {}\n",
                "async gen fn",
            ),
            (
                "module main;\n"
                "pub interface AsyncStreamDefault {\n"
                "    async gen fn next_item(self: &Self): i32 {\n"
                "        yield 1;\n"
                "        return;\n"
                "    }\n"
                "}\n"
                "fn main(): void {}\n",
                "async gen fn default body",
            ),
        ]
        for src, label in deferred:
            with self.subTest(label=label, src=src):
                rc, payload, stderr = self.check_src(src)
                self.assertNotEqual(rc, 0)
                codes = [d["code"] for d in payload["diagnostics"]]
                self.assertIn("E0901", codes, payload)
                self.assertNotIn("E0003", codes, payload)
                self.assertTrue(
                    any("not yet" in d["message"].lower() for d in payload["diagnostics"] if d["code"] == "E0901"),
                    payload,
                )
                self.assertIn("E0901", stderr)

    def test_p05_async_closure(self):
        accepted = [
            (
                "module main;\nimport std::task;\n"
                "fn main(): void {\n"
                "    let f = async fn(x: i32): i32 { return x + 1; };\n"
                "    discard f;\n"
                "}\n",
                "block async closure",
            ),
            (
                "module main;\nimport std::task;\n"
                "fn main(): void {\n"
                "    let base: i32 = 5;\n"
                "    let f = async fn [move base](x: i32): i32 => base + x;\n"
                "    discard f;\n"
                "}\n",
                "move-capture arrow async closure",
            ),
            (
                "module main;\nimport std::task;\n"
                "fn main(): void {\n"
                "    let f = new async fn(x: i32): i32 { return x; };\n"
                "    discard f;\n"
                "}\n",
                "boxed new async closure",
            ),
        ]
        for src, label in accepted:
            with self.subTest(label=label):
                rc, payload, _ = self.check_src(src)
                self.assertEqual(rc, 0, payload)

        deferred = [
            (
                "module main;\n"
                "fn main(): void {\n"
                "    let f = async gen fn(x: i32): i32 { yield x; return; };\n"
                "}\n",
                "async gen closure",
            ),
        ]
        for src, label in deferred:
            with self.subTest(label=label):
                rc, payload, stderr = self.check_src(src)
                self.assertNotEqual(rc, 0)
                codes = [d["code"] for d in payload["diagnostics"]]
                self.assertIn("E0901", codes, payload)
                self.assertNotIn("E0003", codes, payload)
                self.assertTrue(
                    any("not yet" in d["message"].lower() for d in payload["diagnostics"] if d["code"] == "E0901"),
                    payload,
                )
                self.assertIn("E0901", stderr)

    def test_p08_async_gen_decl_emits_e0901_not_e0003(self):
        src = (
            "module main;\n"
            "async fn helper(n: i32): i32 { return n + 1; }\n"
            "pub async gen fn numbers(limit: i32): i32 {\n"
            "    let v = await helper(limit);\n"
            "    yield v;\n"
            "    return;\n"
            "}\n"
            "fn trailing_ok(): i32 { return 42; }\n"
            "fn main(): void {}\n"
        )
        rc, payload, stderr = self.check_src(src)
        self.assertNotEqual(rc, 0)
        codes = [d["code"] for d in payload["diagnostics"]]
        self.assertIn("E0901", codes, payload)
        self.assertNotIn("E0003", codes, payload)
        self.assertIn("async generators", payload["diagnostics"][0]["message"])
        self.assertIn("E0901", stderr)

    def test_async_recursion_hint_names_manual_state_machine(self):
        src = (
            "module main;\n"
            "import std::task;\n"
            "async fn countdown(n: i32): i32 {\n"
            "    if (n <= 0) { return 0; }\n"
            "    return (await countdown(n - 1)) + 1;\n"
            "}\n"
            "fn main(): i32 {\n"
            "    return task::block_on(countdown(3));\n"
            "}\n"
        )
        rc, payload, stderr = self.check_src(src)
        self.assertNotEqual(rc, 0)
        e0901 = [d for d in payload["diagnostics"] if d["code"] == "E0901"]
        self.assertTrue(e0901, payload)
        related_msgs = [r["message"] for d in e0901 for r in d.get("related", [])]
        self.assertTrue(
            any("manual state machine" in m.lower() and "task::Operation" in m for m in related_msgs),
            (e0901, related_msgs),
        )
        self.assertIn("manual state machine", stderr.lower())
        self.assertIn("task::Operation", stderr)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
