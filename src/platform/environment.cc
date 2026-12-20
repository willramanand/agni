#include "platform/environment.h"

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>

#ifdef _WIN32
#include <stdlib.h>

#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <system_error>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // IWYU pragma: keep
#else
#include <unistd.h>
#endif

namespace crux {

#ifdef _WIN32
namespace {
std::wstring ToWide(std::string_view text) {
  if (text.empty()) {
    return {};
  }
  const int count = MultiByteToWideChar(
      CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
  if (count == 0) {
    throw std::system_error(static_cast<int>(GetLastError()),
                            std::system_category());
  }
  std::wstring result(static_cast<std::size_t>(count), L'\0');
  if (!MultiByteToWideChar(CP_UTF8, 0, text.data(),
                           static_cast<int>(text.size()), result.data(),
                           count)) {
    throw std::system_error(static_cast<int>(GetLastError()),
                            std::system_category());
  }
  return result;
}
}  // namespace

ProcessVariable::ProcessVariable(const std::string& key) : key_(ToWide(key)) {}
ProcessVariable::ProcessVariable(const std::string& key,
                                 const std::string& value)
    : key_(ToWide(key)), value_(ToWide(value)) {}
bool ProcessVariable::Apply() const noexcept {
  return _wputenv_s(key_.c_str(), value_.c_str()) == 0;
}
#else
ProcessVariable::ProcessVariable(const std::string& key) : key_(key) {}
ProcessVariable::ProcessVariable(const std::string& key,
                                 const std::string& value)
    : key_(key), value_(value) {}
bool ProcessVariable::Apply() const noexcept {
  return value_ ? ::setenv(key_.c_str(), value_->c_str(), 1) == 0
                : ::unsetenv(key_.c_str()) == 0;
}
#endif

std::optional<std::string> EnvironmentValue(const char* name) {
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
std::optional<std::string> AgniEnv(const char* suffix) {
  if (!suffix || !*suffix) {
    return std::nullopt;
  }
  const std::string primary = std::string("AGNI_") + suffix;
  return EnvironmentValue(primary.c_str());
}

namespace {
std::atomic<int>& StderrTtyOverride() {
  static std::atomic<int> state{-1};  // -1 = unset, 0 = false, 1 = true
  return state;
}
}  // namespace

void SetStderrIsTerminalOverride(std::optional<bool> value) {
  StderrTtyOverride().store(value ? (*value ? 1 : 0) : -1,
                            std::memory_order_release);
}

bool StderrIsTerminal() {
  const int forced = StderrTtyOverride().load(std::memory_order_acquire);
  if (forced >= 0) {
    return forced != 0;
  }
#ifdef _WIN32
  const HANDLE handle = GetStdHandle(STD_ERROR_HANDLE);
  DWORD mode = 0;
  return handle && handle != INVALID_HANDLE_VALUE &&
         GetConsoleMode(handle, &mode) != 0;
#else
  return ::isatty(2) != 0;
#endif
}

std::filesystem::path ExecutablePath() {
#ifdef _WIN32
  char* path = nullptr;
  if (_get_pgmptr(&path) || !path) {
    throw std::runtime_error("cannot locate compiler executable");
  }
  // Resolve symlinks so Agni locates its installed assets relative to the real
  // executable, as /proc/self/exe does on Linux.
  std::error_code error;
  auto resolved = std::filesystem::canonical(path, error);
  return error ? std::filesystem::absolute(path) : resolved;
#else
  return std::filesystem::read_symlink("/proc/self/exe");
#endif
}

}  // namespace crux
