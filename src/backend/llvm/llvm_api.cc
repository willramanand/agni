#include "backend/llvm/llvm_api.h"

#include "config.hpp"
#include "native_tools.hpp"
#include "platform/tool_state.h"
#include "support/tool_name.h"

#include <stdexcept>

namespace crux {
namespace {
template <class Function> void bind(Function& slot, void* address) {
    slot = reinterpret_cast<Function>(address);
}
struct Loaded {
    LlvmApi api;
    std::string error;
};
const Loaded& configured() {
    static const Loaded loaded = [] {
        Loaded result;
        result.error = load_llvm_api(native_tools::library(false), result.api);
        if (result.error.empty()) {
            unsigned major = 0, minor = 0, patch = 0;
            result.api.LLVMGetVersion(&major, &minor, &patch);
            result.error = check_llvm_version(major, minor, patch);
        }
        return result;
    }();
    return loaded;
}
} // namespace

std::string load_llvm_api(const std::filesystem::path& library, LlvmApi& api) {
    const std::string shown = library.string();
    std::string os_error;
    // Only an absolute path: a bare name would go through the loader search (POSIX
    // LD_LIBRARY_PATH / RUNPATH, Windows the application directory), a relative one through the
    // working directory, which may be an untrusted checkout.
    if (!library.empty() && !library.is_absolute()) {
        return "cannot load LLVM library " + shown +
               ": the path is not absolute (set AGNI_LLVM_LIBRARY)";
    }
    ToolLibrary handle(library, ToolLibrary::DialogMode::kInherit, os_error);
    if (!handle) {
        return "cannot load LLVM library " + shown + ": " +
               (library.empty() ? "no LLVM library was configured (AGNI_LLVM_LIBRARY)" : os_error);
    }
    LlvmApi loaded;
#define CRUX_LLVM_FN(name)                                                                         \
    if (void* symbol = handle.Find(#name)) {                                               \
        bind(loaded.name, symbol);                                                                 \
    } else {                                                                                       \
        api = LlvmApi{};                                                                           \
        return "LLVM library " + shown + " lacks " #name;                                          \
    }
#define CRUX_LLVM_INIT(name) CRUX_LLVM_FN(name)
#include "backend/llvm/llvm_api.inc"
    handle.KeepLoaded();
    api = loaded;
    return "";
}

std::string check_llvm_version(unsigned major, unsigned minor, unsigned patch) {
    if (major == 23) {
        return "";
    }
    return "LLVM library is " + std::to_string(major) + "." + std::to_string(minor) + "." +
           std::to_string(patch) + ", " + std::string(tool_name) + " needs 23.x";
}

const LlvmApi& llvm_api() {
    const Loaded& loaded = configured();
    if (!loaded.error.empty()) {
        throw std::runtime_error(loaded.error);
    }
    return loaded.api;
}

} // namespace crux
