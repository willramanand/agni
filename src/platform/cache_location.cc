#include "platform/cache_location.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#include <cstdlib>
#include <cstring>
#include <memory>
#else
#include "platform/environment.h"
#endif

namespace crux {
namespace fs = std::filesystem;
namespace {
// An environment variable as a path; empty or unset -> nullopt. Windows reads
// the UTF-16 value, so profile paths outside the ANSI code page survive.
std::optional<fs::path> ReadEnvironmentPath(const char* name) {
#ifdef _WIN32
  const std::wstring wide(name, name + std::strlen(name));
  wchar_t* value = nullptr;
  size_t size = 0;
  const auto status = _wdupenv_s(&value, &size, wide.c_str());
  std::unique_ptr<wchar_t, decltype(&std::free)> storage(value, &std::free);
  if (status) {
    throw std::runtime_error(std::string("cannot read environment variable ") +
                             name);
  }
  return value && *value ? std::optional<fs::path>(fs::path(value))
                         : std::nullopt;
#else
  const auto value = EnvironmentValue(name);
  return value && !value->empty() ? std::optional<fs::path>(fs::path(*value))
                                  : std::nullopt;
#endif
}
}  // namespace

CacheKeyLocation LocateCacheKey() {
  if (const auto file =
          ReadEnvironmentPath("AGNI_INTERNAL_CACHE_SECRET_FILE")) {
    const fs::path& path = *file;
    if (!path.is_absolute() || !path.has_filename()) {
      throw std::runtime_error(
          "AGNI_INTERNAL_CACHE_SECRET_FILE must be an absolute file path");
    }
    const auto parent = path.parent_path();
    return {parent.parent_path(), parent.filename() / path.filename()};
  }
#ifdef _WIN32
  const auto local = ReadEnvironmentPath("LOCALAPPDATA");
  if (!local || !local->is_absolute()) {
    throw std::runtime_error(
        "cannot locate the cache key: LOCALAPPDATA is not an absolute path");
  }
  return {*local, fs::path("agni") / "cache-key"};
#else
  // XDG Base Directory: a relative XDG_CACHE_HOME is invalid and ignored.
  if (const auto xdg = ReadEnvironmentPath("XDG_CACHE_HOME");
      xdg && xdg->is_absolute()) {
    return {*xdg, fs::path("agni") / "cache-key"};
  }
  const auto home = ReadEnvironmentPath("HOME");
  if (!home || !home->is_absolute()) {
    throw std::runtime_error(
        "cannot locate the cache key: HOME is not an absolute path");
  }
  return {*home / ".cache", fs::path("agni") / "cache-key"};
#endif
}

fs::path CacheSecretPath() {
  auto location = LocateCacheKey();
  return location.base / location.relative;
}

}  // namespace crux
