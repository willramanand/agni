#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Agni
{

struct LoweringOptions
{
    // `--remap-path-prefix=<from>=<to>`, in command order: the last matching
    // prefix of a source path is replaced in debug info and in panic source paths
    // (GCC / Clang, D294).
    std::vector<std::pair<std::string, std::string>> m_Remap = {};
    // H1.5 slice 5d (D83): link name of the `fn(data: Slice<u8>)` fuzz target;
    // set, the entry CGU defines `LLVMFuzzerTestOneInput` calling it instead of
    // `main` (libFuzzer brings its own).
    std::string m_FuzzTarget = {};
    // Optional substring filter (`--test-filter`) applied when lowering test table.
    std::string m_TestFilter = {};
    // RF2.b2 debt (h7-rest): `--emit-header`: the entry CGU defines this exported
    // one-byte constant (c_header's ABI symbol), which the header references.
    // Empty = IR byte-identical.
    std::string m_AbiSymbol;
    // H1.1 (history.md#debug-sanitizers step 1): `--debug=lines|full` builds line
    // tables + scopes (full adds types + variables at H1.2); none = no debug call
    // at all, IR byte-identical.
    enum class Debug
    {
        None,
        Lines,
        Full
    } m_Debug = Debug::None;
    bool m_TraceResources = false;
    // Fault injection: lowering emits one mistyped store, which the IR builder
    // must reject.
    bool m_TypeFault = false;
    // Fault injection: an integer constant is produced at i64 whatever its type,
    // which the producer check in expression() must reject.
    bool m_WidthFault = false;
    // Fault injection: lowering adds `@agni.fault` with an unterminated entry
    // block, which the LLVM verifier must reject
    // (AGNI_INTERNAL_IR_FAULT=ir-verify).
    bool m_VerifyFault = false;
    // Fault injection: lowering adds `@agni.fault.fatal`, which calls the
    // AArch64-only `llvm.aarch64.irg`: the verifier accepts it, x86 instruction
    // selection reports a fatal error ("Cannot select";
    // AGNI_INTERNAL_IR_FAULT=llvm-fatal, D24). Set by the driver for the one CGU
    // the fault goes to (the entry CGU, or AGNI_INTERNAL_IR_FAULT_CGU's index).
    bool m_FatalFault = false;
    // H1.5 (D81): `--sanitize=address`: `sanitize_address` on every defined Agni
    // function (the emit pipeline adds the `asan` pass). Off = no call at all, IR
    // byte-identical.
    bool m_AddressSanitizer = false;
    // R8.2 (D-R8.11): `--sanitize=thread`: `sanitize_thread` on every defined
    // Agni function (the emit pipeline adds `tsan-module` + `tsan`). Off = no
    // call at all, IR byte-identical.
    bool m_ThreadSanitizer = false;
    // H2.4a (D581): `--unsafe-checks=on|off` (default on at O0, off at O2): P0008
    // checks before raw pointer accesses (alignment) and pointer makers (zero
    // address). Off = no IR at all.
    bool m_UnsafeChecks = false;
    // L3 (D639): `agni build <source> --test`: `test` declarations are lowered
    // and the entry CGU's `main` runs them through the runtime's agni_test_main
    // (the root module's own `main` is not the entry). Off = tests are not
    // lowered, IR byte-identical.
    bool m_Test = false;
    // VG (G1b): `agni build <source> --bench`: `bench` declarations are lowered
    // and `main` runs `agni_bench_main`.
    bool m_Bench = false;
    // RF2.a1 (history.md#library-output, D-C380): `--lib shared` on Windows:
    // every `export C fn` gets the `dllexport` storage class (lld-link builds the
    // DLL export table + import library). Off = IR byte-identical.
    bool m_DllExport = false;
    // P08: optimization flag (typically `-O1`..`-O3`) enabling safe lowering
    // optimizations unless overridden via AGNI_INTERNAL_OPT_* env vars.
    bool m_Optimize = false;
    bool m_OptTrace = false;
    // Windows O0/O1: route `@cpu::has(...)` through `agni_cpu_detect()` (CODE) instead
    // of a direct DATA reference to `@agni_cpu_features`, preventing Rule 1 from kicking
    // `agni_runtime` out of `--dev-shared-deps` DLLs.
    bool m_UseCpuDetectCall = false;
    bool m_Coverage = false;
    bool m_HotReload = false;
    std::optional<bool> m_OptBounds;
    std::optional<bool> m_OptAggregate;
    std::optional<bool> m_OptInduction;
    std::optional<bool> m_OptRangeProof;
    std::optional<bool> m_OptAttrs;
    std::optional<bool> m_OptAsync;
};

} // namespace Agni
