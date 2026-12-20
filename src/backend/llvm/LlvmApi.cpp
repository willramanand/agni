#include "backend/llvm/LlvmApi.hpp"

#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <string>

#include "native_tools.hpp"
#include "platform/ToolState.hpp"
#include "support/ToolName.hpp"

namespace Agni {
namespace {
template <class Function>
void Bind(Function& slot, void* address) {
  slot = reinterpret_cast<Function>(address);
}
struct Loaded {
  LlvmApi api;
  std::string error;
};
const Loaded& Configured() {
  static const Loaded kLoaded = [] {
    Loaded result;
    result.error = LoadLlvmApi(native_tools::library(false), result.api);
    if (result.error.empty()) {
      unsigned major = 0, minor = 0, patch = 0;
      result.api.LLVMGetVersion(&major, &minor, &patch);
      result.error = CheckLlvmVersion(major, minor, patch);
    }
    return result;
  }();
  return kLoaded;
}
}  // namespace

std::string LoadLlvmApi(const std::filesystem::path& library, LlvmApi& api) {
  const std::string shown = library.string();
  std::string os_error;
  // Only an absolute path: a bare name would go through the loader search
  // (POSIX LD_LIBRARY_PATH / RUNPATH, Windows the application directory), a
  // relative one through the working directory, which may be an untrusted
  // checkout.
  if (!library.empty() && !library.is_absolute()) {
    return "cannot load LLVM library " + shown +
           ": the path is not absolute (set AGNI_LLVM_LIBRARY)";
  }
  ToolLibrary handle(library, ToolLibrary::DialogMode::Inherit, os_error);
  if (!handle) {
    return "cannot load LLVM library " + shown + ": " +
           (library.empty()
                ? "no LLVM library was configured (AGNI_LLVM_LIBRARY)"
                : os_error);
  }
  LlvmApi loaded;
#define AGNI_LLVM_FN(name)                            \
  if (void* symbol = handle.Find(#name)) {            \
    Bind(loaded.name, symbol);                        \
  } else {                                            \
    api = LlvmApi{};                                  \
    return "LLVM library " + shown + " lacks " #name; \
  }
#define AGNI_LLVM_INIT(name) AGNI_LLVM_FN(name)
#include "backend/llvm/llvm_api.inc"
  handle.KeepLoaded();
  api = loaded;
  return "";
}

std::string CheckLlvmVersion(unsigned major, unsigned minor, unsigned patch) {
  if (major == 23) {
    return "";
  }
  return "LLVM library is " + std::to_string(major) + "." +
         std::to_string(minor) + "." + std::to_string(patch) + ", " +
         std::string(k_ToolName) + " needs 23.x";
}

std::expected<const LlvmApi*, std::string> TryGetLlvmApi() {
  const Loaded& loaded = Configured();
  if (!loaded.error.empty()) {
    return std::unexpected(loaded.error);
  }
  return &loaded.api;
}

const LlvmApi& GetLlvmApi() {
  const Loaded& loaded = Configured();
  if (!loaded.error.empty()) {
    std::fprintf(stderr, "error: %s\n", loaded.error.c_str());
    std::abort();
  }
  return loaded.api;
}

}  // namespace Agni
