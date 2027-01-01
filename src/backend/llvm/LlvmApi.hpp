// Run-time binding of the LLVM C API (fast-builds P1b D19). Agni never links
// LLVM: it loads the selected absolute LLVM 23 library on first use, resolves
// every entry point listed in llvm_api.inc, and checks the version. A build
// that never reaches LLVM (cache hit) never loads it.
#pragma once

#include <llvm-c/Analysis.h>
#include <llvm-c/Comdat.h>
#include <llvm-c/Core.h>
#include <llvm-c/DebugInfo.h>
#include <llvm-c/Error.h>
#include <llvm-c/ErrorHandling.h>
#include <llvm-c/IRReader.h>
#include <llvm-c/Support.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>

#include <expected>
#include <filesystem>
#include <string>

// R10.3: vendored third_party/llvm/MANIFEST omits llvm-c/BitWriter.h, while
// LLVM-C.lib / libLLVM-23.so already export LLVMWriteBitcodeToMemoryBuffer.
extern "C" auto LLVMWriteBitcodeToMemoryBuffer(LLVMModuleRef module) -> LLVMMemoryBufferRef;

namespace Agni
{
struct LlvmApi
{
// The argument names a member and a global function: it cannot be
// parenthesized. NOLINTNEXTLINE(bugprone-macro-parentheses)
#define AGNI_LLVM_FN(member, symbol) decltype(&::symbol) member = nullptr;
// NOLINTNEXTLINE(bugprone-macro-parentheses)
#define AGNI_LLVM_INIT(member, symbol) void (*member)() = nullptr;
#include "backend/llvm/llvm_api.inc"
};

// Loads `library` (an absolute path; no PATH / cwd search), checks its LLVM
// version (23.x), and resolves every symbol of the table. Returns "" on
// success, else a structured actionable error naming the failure (non-absolute
// path, bad identity, OS load error, missing export, wrong major version, or
// process-bound mismatch requiring process isolation / worker restart). Once
// LLVMGetVersion is found the library stays loaded and pinned for the life of
// the process so teardown cannot crash inside LLVM destructors; on failure
// `api` is left empty.
auto LoadLlvmApi(const std::filesystem::path& library, LlvmApi& api) -> std::string;
// "" when `major` is 23, else "LLVM library is <v>, agni needs 23.x".
auto CheckLlvmVersion(unsigned major, unsigned minor, unsigned patch) -> std::string;
// True once an LLVM library has been pinned in this process (never unloaded).
// Pure query: never loads LLVM.
[[nodiscard]]
auto IsLlvmProcessBound() -> bool;
// Canonical path of the process-bound LLVM library, or empty if none is bound
// yet. Pure query: never loads LLVM.
[[nodiscard]]
auto LoadedLlvmLibraryPath() -> std::filesystem::path;
// Checks whether `requestedPath` is compatible with the process-bound LLVM
// library. Returns "" when unbound or when canonical path and file identity
// match; otherwise returns an explicit error stating process isolation /
// worker restart is required. Pure query: never loads LLVM.
[[nodiscard]]
auto CheckLlvmBindingCompatible(const std::filesystem::path& requestedPath) -> std::string;
// The table for the explicit resolved absolute LLVM 23 library path, loaded,
// pinned, and version-checked once. Refuses a different library once bound
// without unloading or reusing the wrong LLVM.
[[nodiscard]]
auto TryGetLlvmApiFor(const std::filesystem::path& resolvedPath) -> std::expected<const LlvmApi*, std::string>;
// The table for the selected LLVM 23 library, loaded and version-checked once.
// Returns the load / version message on failure.
[[nodiscard]]
auto TryGetLlvmApi() -> std::expected<const LlvmApi*, std::string>;
// The table for the selected LLVM 23 library, loaded and version-checked once.
// Aborts after writing the load / version message to stderr on failure.
auto GetLlvmApi() -> const LlvmApi&;
} // namespace Agni
