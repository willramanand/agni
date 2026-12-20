#include "ffi/bind_c/libclang.h"

#include "config.hpp"
#include "model/function.h"
#include "native_tools.hpp"
#include "platform/tool_state.h"
#include "platform/environment.h"

#include <filesystem>
#include <string>

namespace crux::bind_c {
namespace {
template <class Function> void bind(Function& slot, void* address) {
    slot = reinterpret_cast<Function>(address);
}
struct Loaded {
    LibClang api;
    std::string error;
};
Loaded& state() {
    static Loaded loaded;
    return loaded;
}
std::filesystem::path configured_path() {
    return native_tools::library(true);
}
} // namespace

const LibClang* libclang(std::string& error) {
    static const bool attempted = [] {
        Loaded& s = state();
        const std::filesystem::path library = configured_path();
        if (library.empty()) {
            if (const auto chosen = EnvironmentValue("AGNI_LIBCLANG")) {
                s.error = std::filesystem::path(*chosen).is_absolute()
                              ? "cannot load libclang " + *chosen + ": file not found"
                              : "AGNI_LIBCLANG must be an absolute path";
                return true;
            }
            s.error = "libclang is not configured (no libclang found at build time; set "
                      "AGNI_LIBCLANG to its absolute path)";
            return true;
        }
        std::string os_error;
        ToolLibrary handle(library, ToolLibrary::DialogMode::kSuppress, os_error);
        if (!handle) {
            s.error = "cannot load libclang " + library.string() + ": " + os_error;
            return true;
        }
        // NOLINTBEGIN(bugprone-macro-parentheses)
#define CRUX_CLANG_FN(result, name, params)                                                        \
    if (void* address = handle.Find(#name)) {                                              \
        bind(s.api.name, address);                                                                 \
    } else if (s.error.empty()) {                                                                  \
        s.error = "libclang " + library.string() + " lacks " #name;                                \
    }
#include "ffi/bind_c/libclang.inc"
#undef CRUX_CLANG_FN
        // NOLINTEND(bugprone-macro-parentheses)
        // libclang has always retained a successful OS load for process life.
        handle.KeepLoaded();
        return true;
    }();
    (void)attempted;
    const Loaded& s = state();
    if (!s.error.empty()) {
        error = s.error;
        return nullptr;
    }
    return &s.api;
}

std::filesystem::path libclang_path() {
    return configured_path();
}
} // namespace crux::bind_c
