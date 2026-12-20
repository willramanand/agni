// Run-time binding of the LLVM C API (fast-builds P1b D19). Agni never links
// LLVM: it loads the selected absolute LLVM 23 library on first use, resolves
// every entry point listed in llvm_api.inc, and checks the version. A build
// that never reaches LLVM (cache hit) never loads it.
#ifndef AGNI_SRC_BACKEND_LLVM_LLVM_API_H_
#define AGNI_SRC_BACKEND_LLVM_LLVM_API_H_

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
extern "C" LLVMMemoryBufferRef LLVMWriteBitcodeToMemoryBuffer(
    LLVMModuleRef module);

namespace crux {
struct LlvmApi {
// The argument names a member and a global function: it cannot be
// parenthesized. NOLINTNEXTLINE(bugprone-macro-parentheses)
#define AGNI_LLVM_FN(name) decltype(&::name) name = nullptr;
// NOLINTNEXTLINE(bugprone-macro-parentheses)
#define AGNI_LLVM_INIT(name) void (*name)() = nullptr;
#include "backend/llvm/llvm_api.inc"
};

// Loads `library` (an absolute path; no PATH / cwd search) and resolves every
// symbol of the table. Returns "" on success, else "cannot load LLVM library
// <p>: <os error>" or "LLVM library <p> lacks <sym>". On success the library
// stays loaded for the life of the process; on a missing symbol it is unloaded
// again and `api` is left empty.
std::string LoadLlvmApi(const std::filesystem::path& library, LlvmApi& api);
// "" when `major` is 23, else "LLVM library is <v>, agni needs 23.x".
std::string CheckLlvmVersion(unsigned major, unsigned minor, unsigned patch);
// The table for the selected LLVM 23 library, loaded and version-checked once.
// Returns the load / version message on failure.
[[nodiscard]] std::expected<const LlvmApi*, std::string> TryGetLlvmApi();
// The table for the selected LLVM 23 library, loaded and version-checked once.
// Aborts after writing the load / version message to stderr on failure.
const LlvmApi& GetLlvmApi();
}  // namespace crux

#endif  // AGNI_SRC_BACKEND_LLVM_LLVM_API_H_
