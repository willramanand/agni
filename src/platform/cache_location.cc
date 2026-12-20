#include "platform/cache_location.h"

#include <cstddef>
#include <expected>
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
std::expected<std::optional<fs::path>, std::string> ReadEnvironmentPath(
    const char* name) {
#ifdef _WIN32
  const std::wstring wide(name, name + std::strlen(name));
  wchar_t* value = nullptr;
  size_t size = 0;
  const auto status = _wdupenv_s(&value, &size, wide.c_str());
  std::unique_ptr<wchar_t, decltype(&std::free)> storage(value, &std::free);
  if (status) {
    return std::unexpected(std::string("cannot read environment variable ") +
                           name);
  }
  return value && *value ? std::optional<fs::path>(fs::path(value))
                         : std::nullopt;
#else
  const auto value = TryEnvironmentValue(name);
  if (!value) {
    return std::unexpected(value.error());
  }
  return *value && !(*value)->empty()
             ? std::optional<fs::path>(fs::path(**value))
             : std::nullopt;
#endif
}
}  // namespace

std::expected<CacheKeyLocation, std::string> TryLocateCacheKey() {
  const auto file = ReadEnvironmentPath("AGNI_INTERNAL_CACHE_SECRET_FILE");
  if (!file) {
    return std::unexpected(file.error());
  }
  if (*file) {
    const fs::path& path = **file;
    if (!path.is_absolute() || !path.has_filename()) {
      return std::unexpected(
          "AGNI_INTERNAL_CACHE_SECRET_FILE must be an absolute file path");
    }
    const auto parent = path.parent_path();
    return CacheKeyLocation{parent.parent_path(),
                            parent.filename() / path.filename()};
  }
#ifdef _WIN32
  const auto local = ReadEnvironmentPath("LOCALAPPDATA");
  if (!local) {
    return std::unexpected(local.error());
  }
  if (!*local || !(*local)->is_absolute()) {
    return std::unexpected(
        "cannot locate the cache key: LOCALAPPDATA is not an absolute path");
  }
  return CacheKeyLocation{**local, fs::path("agni") / "cache-key"};
#else
  // XDG Base Directory: a relative XDG_CACHE_HOME is invalid and ignored.
  const auto xdg = ReadEnvironmentPath("XDG_CACHE_HOME");
  if (!xdg) {
    return std::unexpected(xdg.error());
  }
  if (*xdg && (*xdg)->is_absolute()) {
    return CacheKeyLocation{**xdg, fs::path("agni") / "cache-key"};
  }
  const auto home = ReadEnvironmentPath("HOME");
  if (!home) {
    return std::unexpected(home.error());
  }
  if (!*home || !(*home)->is_absolute()) {
    return std::unexpected(
        "cannot locate the cache key: HOME is not an absolute path");
  }
  return CacheKeyLocation{**home / ".cache", fs::path("agni") / "cache-key"};
#endif
}

// Wave R6: remove once callers use Try*
CacheKeyLocation LocateCacheKey() {
  auto location = TryLocateCacheKey();
  if (!location) {
    throw std::runtime_error(location.error());
  }
  return *location;
}

std::expected<fs::path, std::string> TryCacheSecretPath() {
  auto location = TryLocateCacheKey();
  if (!location) {
    return std::unexpected(location.error());
  }
  return location->base / location->relative;
}

// Wave R6: remove once callers use Try*
fs::path CacheSecretPath() {
  auto path = TryCacheSecretPath();
  if (!path) {
    throw std::runtime_error(path.error());
  }
  return *path;
}

}  // namespace crux
