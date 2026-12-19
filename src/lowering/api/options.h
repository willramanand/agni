#ifndef AGNI_SRC_LOWERING_API_OPTIONS_H_
#define AGNI_SRC_LOWERING_API_OPTIONS_H_

#include <string>
#include <utility>
#include <vector>

namespace crux {

struct LoweringOptions {
  bool trace_resources = false;
  // Fault injection: lowering emits one mistyped store, which the IR builder
  // must reject.
  bool type_fault = false;
  // Fault injection: an integer constant is produced at i64 whatever its type,
  // which the producer check in expression() must reject.
  bool width_fault = false;
  // Fault injection: lowering adds `@crux.fault` with an unterminated entry
  // block, which the LLVM verifier must reject
  // (AGNI_INTERNAL_IR_FAULT=ir-verify).
  bool verify_fault = false;
  // Fault injection: lowering adds `@crux.fault.fatal`, which calls the
  // AArch64-only `llvm.aarch64.irg`: the verifier accepts it, x86 instruction
  // selection reports a fatal error ("Cannot select";
  // AGNI_INTERNAL_IR_FAULT=llvm-fatal, D24). Set by the driver for the one CGU
  // the fault goes to (the entry CGU, or AGNI_INTERNAL_IR_FAULT_CGU's index).
  bool fatal_fault = false;
  // H1.1 (history.md#debug-sanitizers step 1): `--debug=lines|full` builds line
  // tables + scopes (full adds types + variables at H1.2); none = no debug call
  // at all, IR byte-identical.
  enum class Debug { None, Lines, Full } debug = Debug::None;
  // `--remap-path-prefix=<from>=<to>`, in command order: the last matching
  // prefix of a source path is replaced in debug info and in panic source paths
  // (GCC / Clang, D294).
  std::vector<std::pair<std::string, std::string>> remap = {};
  // H1.5 (D81): `--sanitize=address`: `sanitize_address` on every defined Agni
  // function (the emit pipeline adds the `asan` pass). Off = no call at all, IR
  // byte-identical.
  bool address_sanitizer = false;
  // R8.2 (D-R8.11): `--sanitize=thread`: `sanitize_thread` on every defined
  // Agni function (the emit pipeline adds `tsan-module` + `tsan`). Off = no
  // call at all, IR byte-identical.
  bool thread_sanitizer = false;
  // H1.5 slice 5d (D83): link name of the `fn(data: Slice<u8>)` fuzz target;
  // set, the entry CGU defines `LLVMFuzzerTestOneInput` calling it instead of
  // `main` (libFuzzer brings its own).
  std::string fuzz_target = {};
  // H2.4a (D581): `--unsafe-checks=on|off` (default on at O0, off at O2): P0008
  // checks before raw pointer accesses (alignment) and pointer makers (zero
  // address). Off = no IR at all.
  bool unsafe_checks = false;
  // L3 (D639): `agni build <source> --test`: `test` declarations are lowered
  // and the entry CGU's `main` runs them through the runtime's crux_test_main
  // (the root module's own `main` is not the entry). Off = tests are not
  // lowered, IR byte-identical.
  bool test = false;
  // VG (G1b): `agni build <source> --bench`: `bench` declarations are lowered
  // and `main` runs `crux_bench_main`.
  bool bench = false;
  // RF2.a1 (history.md#library-output, D-C380): `--lib shared` on Windows:
  // every `export C fn` gets the `dllexport` storage class (lld-link builds the
  // DLL export table + import library). Off = IR byte-identical.
  bool dll_export = false;
  // RF2.b2 debt (h7-rest): `--emit-header`: the entry CGU defines this exported
  // one-byte constant (c_header's ABI symbol), which the header references.
  // Empty = IR byte-identical.
  std::string abi_symbol;
};
// `path` with the last `remap` prefix that matches on a component boundary
// replaced (or unchanged). Windows: `/` and `\` equal, ASCII case-insensitive.
std::string remap_path(
    const std::string& path,
    const std::vector<std::pair<std::string, std::string>>& remap);

}  // namespace crux

#endif  // AGNI_SRC_LOWERING_API_OPTIONS_H_
