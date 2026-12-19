#include "platform/environment.h"

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace crux {

std::optional<std::string> environment_value(const char* name) {
#ifdef _WIN32
    char* value = nullptr;
    size_t size = 0;
    auto status = _dupenv_s(&value, &size, name);
    std::unique_ptr<char, decltype(&std::free)> storage(value, &std::free);
    if (status) {
        throw std::runtime_error("cannot inspect compiler environment");
    }
#else
    const char* value = std::getenv(name);
#endif
    return value ? std::optional<std::string>{value} : std::nullopt;
}
std::optional<std::string> agni_env(const char* suffix) {
    if (!suffix || !*suffix) {
        return std::nullopt;
    }
    const std::string primary = std::string("AGNI_") + suffix;
    return environment_value(primary.c_str());
}

namespace {
std::atomic<int>& stderr_tty_override() {
    static std::atomic<int> state{-1}; // -1 = unset, 0 = false, 1 = true
    return state;
}
} // namespace

void set_stderr_is_terminal_override(std::optional<bool> value) {
    stderr_tty_override().store(value ? (*value ? 1 : 0) : -1, std::memory_order_release);
}

bool stderr_is_terminal() {
    const int forced = stderr_tty_override().load(std::memory_order_acquire);
    if (forced >= 0) {
        return forced != 0;
    }
#ifdef _WIN32
    const HANDLE handle = GetStdHandle(STD_ERROR_HANDLE);
    DWORD mode = 0;
    return handle && handle != INVALID_HANDLE_VALUE && GetConsoleMode(handle, &mode) != 0;
#else
    return ::isatty(2) != 0;
#endif
}

std::filesystem::path executable_path() {
#ifdef _WIN32
    char* path = nullptr;
    if (_get_pgmptr(&path) || !path) {
        throw std::runtime_error("cannot locate compiler executable");
    }
    // Resolve symlinks so Agni locates its installed assets relative to the real executable,
    // as /proc/self/exe does on Linux.
    std::error_code error;
    auto resolved = std::filesystem::canonical(path, error);
    return error ? std::filesystem::absolute(path) : resolved;
#else
    return std::filesystem::read_symlink("/proc/self/exe");
#endif
}

} // namespace crux
