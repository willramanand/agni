"""L10.4 Part 2a tests: contextual `pin` parameter syntax, rejections, formatter, and doc signature."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def _default_bin(name: str) -> Path:
    exe = f"{name}.exe" if os.name == "nt" else name
    if build_dir := os.environ.get("CRUX_BUILD_DIR"):
        return (Path(build_dir) / exe).resolve()
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


COMPILER = _default_bin("agnic")
CLI = _default_bin("agni")


class L104PinParserTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l10_4_pin-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            CRUX_FMT_ENGINE="cxx",
        )
        self.env.pop("CRUX_DAEMON", None)

    def check_ok(self, name: str, source: str):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = subprocess.run(
            [
                str(COMPILER),
                "check",
                "-j",
                "1",
                str(src),
                "--format",
                "json",
                "--cache-root",
                str(self.root / "cache"),
            ],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        return json.loads(res.stdout)

    def check_reject(self, name: str, source: str, expected_code: str):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = subprocess.run(
            [
                str(COMPILER),
                "check",
                "-j",
                "1",
                str(src),
                "--format",
                "json",
                "--cache-root",
                str(self.root / "cache"),
            ],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        report = json.loads(res.stdout)
        codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
        self.assertIn(expected_code, codes, (name, report))
        return report

    def test_valid_pin_parameter_forms(self):
        src = """module pin_valid;

struct Task<T> {
    value: T;
}

struct Op {
    count: i32;
}

pub interface OperationStep {
    fn poll(pin self: &mut Self): i32;
}

pub struct ConcreteOp impl OperationStep {
    count: i32;
}

pub fn ConcreteOp.poll(pin self: &mut Self): i32 {
    self.count += 1;
    return self.count;
}

pub struct InheritOp impl OperationStep {
    count: i32;
}

pub fn InheritOp.poll(self: &mut Self): i32 {
    self.count += 2;
    return self.count;
}

pub struct RebindOp {
    count: i32;
}

pub fn RebindOp.step_pin_var(pin var self: &mut Self): i32 {
    self.count += 1;
    return self.count;
}

pub fn RebindOp.step_var_pin(var pin self: &mut Self): i32 {
    self.count += 1;
    return self.count;
}

pub fn drive(
    pin slot: &mut Task<i32>,
    pin var second: &mut Op,
    var pin third: &mut Op,
): i32 {
    let cb = fn(pin x: &mut Op): i32 => x.count;
    return slot.value + cb(second) + third.count;
}

fn main(): i32 {
    return 0;
}
"""
        self.check_ok("valid_pin", src)

    def test_contextual_pin_identifiers_preserved(self):
        src = """module pin_contextual;

struct Op {
    value: i32;
}

struct PinBox {
    pin: i32;
}

pub fn pin(pin: i32): i32 {
    let local = pin;
    return local;
}

pub fn var_pin(var pin: i32): i32 {
    pin += 1;
    return pin;
}

pub fn pin_named_param(pin pin: &mut Op): i32 {
    return pin.value;
}

pub fn pin_var_named_param(pin var pin: &mut Op): i32 {
    return pin.value;
}

pub fn var_pin_named_param(var pin pin: &mut Op): i32 {
    return pin.value;
}

fn main(): i32 {
    let call_pin = pin(10);
    let pin = call_pin;
    var next_pin = pin;
    let b = PinBox { pin: next_pin };
    next_pin += b.pin;
    return var_pin(next_pin);
}
"""
        self.check_ok("contextual_pin", src)

    def test_invalid_pin_parameter_forms_rejected(self):
        cases = [
            ("non_mut_val", "module m;\nfn f(pin x: i32): void {}\n", "E0211"),
            ("non_mut_ref", "module m;\nstruct Op { v: i32; }\nfn f(pin x: &Op): void {}\n", "E0211"),
            ("non_mut_own", "module m;\nstruct Op { v: i32; }\nfn f(pin x: own Op): void {}\n", "E0211"),
            ("non_mut_tuple", "module m;\nfn f(pin x: (i32, i32)): void {}\n", "E0211"),
            ("non_mut_fn", "module m;\nfn f(pin x: fn(): void): void {}\n", "E0211"),
            ("non_mut_self_val", "module m;\nstruct S { v: i32; }\nfn S.f(pin self: Self): void {}\n", "E0211"),
            ("non_mut_self_ref", "module m;\nstruct S { v: i32; }\nfn S.f(pin self: &Self): void {}\n", "E0211"),
            ("dup_pin", "module m;\nfn f(pin pin x: &mut i32): void {}\n", "E0003"),
            ("dup_pin_var_pin", "module m;\nfn f(pin var pin x: &mut i32): void {}\n", "E0003"),
            ("dup_var_pin_pin", "module m;\nfn f(var pin pin x: &mut i32): void {}\n", "E0003"),
            ("pin_with_params", "module m;\nfn f(pin params x: Slice<i32>): void {}\n", "E0003"),
            ("params_with_pin", "module m;\nfn f(params pin x: Slice<i32>): void {}\n", "E0003"),
            ("extern_c_pin", "module m;\nextern C fn f(pin x: &mut i32): void;\n", "E0003"),
        ]
        for name, src, code in cases:
            self.check_reject(name, src, code)

    def test_formatter_roundtrip_preserves_pin(self):
        unformatted = """module pin_fmt;
struct Op{v:i32;}
pub interface Step{fn poll(pin self:&mut Self):i32;}
pub fn drive(pin slot:&mut Op,pin var a:&mut Op,var pin b:&mut Op,pin:i32):i32{
let cb=fn(pin x:&mut Op):i32=>x.v;
return cb(slot)+a.v+b.v+pin;
}
pub fn drive_var(var pin:i32):i32{pin+=1;return pin;}
pub fn same_name(pin pin:&mut Op):i32{return pin.v;}
"""
        filepath = self.root / "pin_fmt.agni"
        fmt1 = subprocess.run(
            [str(CLI), "fmt", "--stdin", "--stdin-filepath", str(filepath)],
            input=unformatted,
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(fmt1.returncode, 0, (fmt1.stdout, fmt1.stderr))
        formatted = fmt1.stdout
        self.assertIn("fn poll(pin self: &mut Self): i32;", formatted)
        self.assertIn("pin slot: &mut Op", formatted)
        self.assertIn("pin var a: &mut Op", formatted)
        self.assertIn("var pin b: &mut Op", formatted)
        self.assertIn("pin: i32", formatted)
        self.assertIn("var pin: i32", formatted)
        self.assertIn("fn same_name(pin pin: &mut Op): i32", formatted)
        self.assertIn("fn(pin x: &mut Op): i32 => x.v", formatted)

        # Idempotent check + parser accepts formatted output.
        chk = subprocess.run(
            [str(CLI), "fmt", "--stdin", "--stdin-filepath", str(filepath), "--check"],
            input=formatted,
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(chk.returncode, 0, (chk.stdout, chk.stderr))
        self.check_ok("pin_fmt_roundtrip", formatted)

    def test_doc_signature_printer_outputs_pin(self):
        src = """module pin_doc;

/// An operation handle.
pub struct Op {
    /// Step value.
    pub v: i32;
}

/// Step interface.
pub interface Step {
    /// Poll step.
    fn poll(pin self: &mut Self): i32;
}

/// Concrete step.
pub struct MyOp impl Step {
    /// Step value.
    pub v: i32;
}

/// Concrete poll.
pub fn MyOp.poll(pin self: &mut Self): i32 {
    return self.v;
}

/// Drive with pinned slot and plain pin identifier.
pub fn drive(pin slot: &mut Op, pin: i32): i32 {
    return slot.v + pin;
}

/// Function named pin with parameter named pin.
pub fn pin(pin: i32): i32 {
    return pin;
}
"""
        src_path = self.root / "pin_doc.agni"
        doc_json = self.root / "pin_doc.json"
        src_path.write_text(src, encoding="utf-8")
        res = subprocess.run(
            [str(COMPILER), "doc", str(src_path), "--format", "json", "--out", str(doc_json)],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
        doc = json.loads(doc_json.read_text(encoding="utf-8"))
        sigs = {item["id"]: item["signature"] for item in doc["modules"][0]["items"]}
        self.assertEqual(sigs["pin_doc::Step.poll"], "fn poll(pin self: &mut Self): i32")
        self.assertIn("(pin self: &mut Self)", sigs["pin_doc::MyOp.poll"])
        self.assertIn("(pin slot: &mut Op, pin: i32)", sigs["pin_doc::drive"])
        self.assertEqual(sigs["pin_doc::pin"], "pub fn pin(pin: i32): i32")

    def test_dual_interface_one_pin_one_non_pin(self):
        # Single impl method satisfying two interface requirements where one requires `pin`
        # and the other does not (both declaration/impl orders).
        src = """module dual_pin_ifaces;

pub interface WithPin {
    fn step(pin self: &mut Self): i32;
}

pub interface NoPin {
    fn step(self: &mut Self): i32;
}

pub struct DualA impl WithPin, NoPin {
    v: i32;
}

pub fn DualA.step(self: &mut Self): i32 {
    self.v += 1;
    return self.v;
}

pub struct DualB impl NoPin, WithPin {
    v: i32;
}

pub fn DualB.step(self: &mut Self): i32 {
    self.v += 2;
    return self.v;
}

fn main(): i32 {
    var a = DualA { v: 1 };
    var b = DualB { v: 2 };
    return a.step() + b.step();
}
"""
        self.check_ok("dual_pin_ifaces", src)


if __name__ == "__main__":
    unittest.main()
