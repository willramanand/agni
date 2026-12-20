#pragma once

#include "config.hpp"
#include "platform/Environment.hpp"
#include "platform/ToolState.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace Agni::native_tools {
namespace fs = std::filesystem;

// Shared with stdlib resolution. A copied executable never uses build-machine paths.
bool development();

#ifdef _WIN32
struct WindowsSdk {
    std::vector<fs::path> libraries;
    std::vector<fs::path> includes;
};
const WindowsSdk& installed_windows_sdk();
#endif

inline fs::path regular(const fs::path& path, bool preserve_leaf = false) {
    std::error_code ec;
    if (!path.is_absolute() || !fs::is_regular_file(path, ec)) {
        return {};
    }
    // Multicall binaries (ld.lld -> lld, llvm-ar, llvm-symbolizer) dispatch by argv[0].
    auto resolved = fs::canonical(preserve_leaf ? path.parent_path() : path, ec);
    if (ec || !resolved.is_absolute()) {
        return {};
    }
    return preserve_leaf ? resolved / path.filename() : resolved;
}

inline fs::path select_tool(const char* key, const char* configured, const char* windows,
                            const char* linux_name) {
    if (const auto requested = TryEnvironmentValue(key); requested && *requested) {
        return regular(**requested, true);
    }
    if (development()) {
        return regular(configured, true);
    }
#ifdef _WIN32
    (void)linux_name;
    const auto root_env = TryEnvironmentValue("ProgramFiles");
    const fs::path root = (root_env && *root_env) ? **root_env : std::string{};
    return root.is_absolute() ? regular(root / "LLVM" / "bin" / windows, true) : fs::path{};
#elif defined(__linux__)
    (void)windows;
    if (auto file = regular(fs::path("/usr/lib/llvm-23/bin") / linux_name, true); !file.empty()) {
        return file;
    }
    return regular(fs::path("/usr/bin") / (std::string(linux_name) + "-23"), true);
#else
    (void)windows;
    (void)linux_name;
    return {};
#endif
}

inline fs::path clang() {
    return select_tool("AGNI_CLANG", CRUX_CLANG_PATH, "clang.exe", "clang");
}
inline fs::path linker() {
    return select_tool("AGNI_LLD", CRUX_LINKER_PATH, "lld-link.exe", "ld.lld");
}
inline fs::path archiver() {
#ifdef _WIN32
    return linker(); // lld-link /lib
#else
    return select_tool("AGNI_LLVM_AR", CRUX_ARCHIVER_PATH, "", "llvm-ar");
#endif
}
inline fs::path symbolizer() {
    return select_tool("AGNI_LLVM_SYMBOLIZER", CRUX_LLVM_SYMBOLIZER_PATH, "llvm-symbolizer.exe",
                       "llvm-symbolizer");
}

inline fs::path library(bool frontend, bool preserve_leaf = false) {
    const auto select_file = [preserve_leaf](const fs::path& file) {
        return regular(file, preserve_leaf);
    };
    const char* key = frontend ? "AGNI_LIBCLANG" : "AGNI_LLVM_LIBRARY";
    if (const auto requested = TryEnvironmentValue(key); requested && *requested) {
        return select_file(**requested);
    }
    if (development()) {
        return select_file(frontend ? CRUX_LIBCLANG_LIBRARY : CRUX_LLVM_LIBRARY);
    }
#ifdef _WIN32
    const auto root_env = TryEnvironmentValue("ProgramFiles");
    const fs::path root = (root_env && *root_env) ? **root_env : std::string{};
    if (root.is_absolute()) {
        return select_file(root / "LLVM" / "bin" / (frontend ? "libclang.dll" : "LLVM-C.dll"));
    }
#elif defined(__linux__)
    // A versioned prefix may use an unversioned .so symlink. Generic system directories
    // require a major-versioned file. Never pass a bare name to dlopen.
    const fs::path prefix = "/usr/lib/llvm-23/lib";
    if (auto path = select_file(prefix / (frontend ? "libclang.so" : "libLLVM.so"));
        !path.empty()) {
        return path;
    }
    for (const auto& dir : {prefix, fs::path("/usr/lib/x86_64-linux-gnu"), fs::path("/usr/lib")}) {
        for (const auto* name : {frontend ? "libclang-23.so" : "libLLVM-23.so",
                                 frontend ? "libclang-23.so.1" : "libLLVM-23.so.1",
                                 frontend ? "libclang.so.23.1" : "libLLVM.so.23.1",
                                 frontend ? "libclang.so.23" : "libLLVM.so.23"}) {
            if (auto path = select_file(dir / name); !path.empty()) {
                return path;
            }
        }
    }
#endif
    return {};
}

inline bool use_captured_sdk() {
    if (!development()) {
        return false;
    }
    const auto same_driver = [](const char* key, const char* configured) {
        const auto value = TryEnvironmentValue(key);
        return !value || !*value || (!(*value)->empty() && fs::path(**value) == fs::path(configured));
    };
    return same_driver("AGNI_CLANG", CRUX_CLANG_PATH) && same_driver("AGNI_LLD", CRUX_LINKER_PATH);
}

inline std::string identity(const fs::path& file) {
    if (file.empty()) {
        return "missing";
    }
    std::error_code ec;
    const auto size = fs::file_size(file, ec);
    if (ec) {
        return "missing";
    }
    const auto stamp = fs::last_write_time(file, ec);
    return ec ? "missing"
              : file.string() + "\n" + std::to_string(size) + "\n" +
                    std::to_string(stamp.time_since_epoch().count());
}

inline std::string loaded_identity() {
    return identity(library(false)) + "\n" + identity(library(true));
}

// CMake records a delta against the plain link. Reuse its flag order but locate
// compiler-rt beside the selected host Clang. LLVM's two supported x64 layouts
// differ in where they encode the target (directory or filename).
inline fs::path resource_root() {
    const auto driver = regular(clang());
    return driver.empty() ? fs::path{} : driver.parent_path().parent_path() / "lib/clang/23/lib";
}

inline fs::path runtime_file(const fs::path& captured) {
    if (captured.empty() || use_captured_sdk()) {
        return captured;
    }
    const auto root = resource_root();
    if (root.empty()) {
        return {};
    }
    const auto name = captured.filename().string();
#ifdef _WIN32
    for (const auto* dir : {"windows", "x86_64-pc-windows-msvc"}) {
        if (auto file = regular(root / dir / name); !file.empty()) {
            return file;
        }
    }
#else
    auto generic = name;
    if (const auto pos = generic.find("-x86_64."); pos != std::string::npos) {
        generic.erase(pos, 7);
    }
    if (auto file = regular(root / "x86_64-unknown-linux-gnu" / generic); !file.empty()) {
        return file;
    }
    if (auto file = regular(root / "x86_64-pc-linux-gnu" / generic); !file.empty()) {
        return file;
    }
    if (const auto pos = generic.rfind(".a"); pos != std::string::npos) {
        return regular(root / "linux" / generic.insert(pos, "-x86_64"));
    }
#endif
    return {};
}

inline std::optional<std::string> sanitizer_argument(std::string_view captured) {
    if (use_captured_sdk()) {
        return std::string(captured);
    }
    std::string_view prefix;
    for (const auto marker : {"-wholearchive:", "--dynamic-list="}) {
        if (captured.starts_with(marker)) {
            prefix = marker;
            captured.remove_prefix(prefix.size());
            break;
        }
    }
    const fs::path path(captured);
    if (!path.is_absolute()) {
        return std::string(prefix) + std::string(captured);
    }
    auto file = runtime_file(path);
    if (file.empty()) {
        return std::nullopt;
    }
    return std::string(prefix) + file.string();
}

inline bool sanitizer_available(const char* const* args) {
    if (!*args) {
        return false;
    }
    for (; *args; ++args) {
        if (!sanitizer_argument(*args)) {
            return false;
        }
    }
    return true;
}

// A timing report must never cause the first load of LLVM.
inline bool IsLlvmMapped() {
    return IsLibraryMapped(library(false));
}
} // namespace Agni::native_tools
