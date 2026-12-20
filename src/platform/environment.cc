#include "platform/environment.h"

#include <atomic>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#ifdef _WIN32
#include <stdlib.h>

#include <cstddef>
#include <memory>
#include <string_view>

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
std::expected<std::wstring, std::string> ToWide(std::string_view text) {
  if (text.empty()) {
    return std::wstring{};
  }
  const int count = MultiByteToWideChar(
      CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
  if (count == 0) {
    return std::unexpected(
        std::error_code(static_cast<int>(GetLastError()), std::system_category())
            .message());
  }
  std::wstring result(static_cast<std::size_t>(count), L'\0');
  if (!MultiByteToWideChar(CP_UTF8, 0, text.data(),
                           static_cast<int>(text.size()), result.data(),
                           count)) {
    return std::unexpected(
        std::error_code(static_cast<int>(GetLastError()), std::system_category())
            .message());
  }
  return result;
}
}  // namespace

ProcessVariable::ProcessVariable(const std::string& key) {
  if (auto wide = ToWide(key)) {
    key_ = std::move(*wide);
  } else {
    valid_ = false;
  }
}
ProcessVariable::ProcessVariable(const std::string& key,
                                 const std::string& value) {
  auto wide_key = ToWide(key);
  auto wide_value = ToWide(value);
  if (wide_key && wide_value) {
    key_ = std::move(*wide_key);
    value_ = std::move(*wide_value);
  } else {
    valid_ = false;
  }
}
std::expected<ProcessVariable, std::string> ProcessVariable::TryCreate(
    const std::string& key) {
  auto wide = ToWide(key);
  if (!wide) {
    return std::unexpected(wide.error());
  }
  ProcessVariable var;
  var.key_ = std::move(*wide);
  return var;
}
std::expected<ProcessVariable, std::string> ProcessVariable::TryCreate(
    const std::string& key, const std::string& value) {
  auto wide_key = ToWide(key);
  if (!wide_key) {
    return std::unexpected(wide_key.error());
  }
  auto wide_value = ToWide(value);
  if (!wide_value) {
    return std::unexpected(wide_value.error());
  }
  ProcessVariable var;
  var.key_ = std::move(*wide_key);
  var.value_ = std::move(*wide_value);
  return var;
}
bool ProcessVariable::Apply() const noexcept {
  return valid_ && _wputenv_s(key_.c_str(), value_.c_str()) == 0;
}
#else
ProcessVariable::ProcessVariable(const std::string& key) : key_(key) {}
ProcessVariable::ProcessVariable(const std::string& key,
                                 const std::string& value)
    : key_(key), value_(value) {}
std::expected<ProcessVariable, std::string> ProcessVariable::TryCreate(
    const std::string& key) {
  return ProcessVariable(key);
}
std::expected<ProcessVariable, std::string> ProcessVariable::TryCreate(
    const std::string& key, const std::string& value) {
  return ProcessVariable(key, value);
}
bool ProcessVariable::Apply() const noexcept {
  return value_ ? ::setenv(key_.c_str(), value_->c_str(), 1) == 0
                : ::unsetenv(key_.c_str()) == 0;
}
#endif

std::expected<std::optional<std::string>, std::string> TryEnvironmentValue(
    const char* name) {
#ifdef _WIN32
  char* value = nullptr;
  size_t size = 0;
  auto status = _dupenv_s(&value, &size, name);
  std::unique_ptr<char, decltype(&std::free)> storage(value, &std::free);
  if (status) {
    return std::unexpected("cannot inspect compiler environment");
  }
#else
  const char* value = std::getenv(name);
#endif
  return value ? std::optional<std::string>{value} : std::nullopt;
}
// Wave R6: remove once callers use Try*
std::optional<std::string> EnvironmentValue(const char* name) {
  auto value = TryEnvironmentValue(name);
  if (!value) {
    throw std::runtime_error(value.error());
  }
  return std::move(*value);
}
std::expected<std::optional<std::string>, std::string> TryAgniEnv(
    const char* suffix) {
  if (!suffix || !*suffix) {
    return std::optional<std::string>{};
  }
  const std::string primary = std::string("AGNI_") + suffix;
  return TryEnvironmentValue(primary.c_str());
}
// Wave R6: remove once callers use Try*
std::optional<std::string> AgniEnv(const char* suffix) {
  auto value = TryAgniEnv(suffix);
  if (!value) {
    throw std::runtime_error(value.error());
  }
  return std::move(*value);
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

std::expected<std::filesystem::path, std::string> TryExecutablePath() {
#ifdef _WIN32
  char* path = nullptr;
  if (_get_pgmptr(&path) || !path) {
    return std::unexpected("cannot locate compiler executable");
  }
  // Resolve symlinks so Agni locates its installed assets relative to the real
  // executable, as /proc/self/exe does on Linux.
  std::error_code error;
  auto resolved = std::filesystem::canonical(path, error);
  if (!error) {
    return resolved;
  }
  std::error_code abs_error;
  auto absolute = std::filesystem::absolute(path, abs_error);
  if (abs_error) {
    return std::unexpected("cannot locate compiler executable: " +
                           abs_error.message());
  }
  return absolute;
#else
  std::error_code error;
  auto resolved = std::filesystem::read_symlink("/proc/self/exe", error);
  if (error) {
    return std::unexpected("cannot locate compiler executable: " +
                           error.message());
  }
  return resolved;
#endif
}

// Wave R6: remove once callers use Try*
std::filesystem::path ExecutablePath() {
  auto path = TryExecutablePath();
  if (!path) {
    throw std::runtime_error(path.error());
  }
  return std::move(*path);
}

}  // namespace crux
