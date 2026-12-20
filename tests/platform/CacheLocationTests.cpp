#include "platform/CacheLocation.hpp"

#include <exception>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#include "platform/Environment.hpp"

namespace {
namespace fs = std::filesystem;

void Require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

void Set(const char* name, const std::string& value) {
  Require(Agni::ProcessVariable(name, value).Apply(), "set test path");
}

void Unset(const char* name) {
  Require(Agni::ProcessVariable(name).Apply(), "unset test path");
}

void CheckPath(const fs::path& base, const fs::path& relative) {
  const auto location = Agni::TryLocateCacheKey();
  Require(location.has_value(), "expected valid cache key location");
  Require(location->base == base, "wrong trusted root");
  Require(location->relative == relative, "wrong checked path");
  const auto secret = Agni::TryCacheSecretPath();
  Require(secret.has_value() && *secret == base / relative,
          "wrong cache key path");
}

void CheckRejected(const char* expected) {
  const auto location = Agni::TryLocateCacheKey();
  Require(!location.has_value(), "accepted invalid location");
  Require(location.error() == expected, "wrong path diagnostic");
}
}  // namespace

int main() try {
#ifdef _WIN32
  const fs::path root = "C:/agni path";
  Set("LOCALAPPDATA", "relative");
#else
  const fs::path root = "/agni path";
  Set("HOME", "relative");
  Set("XDG_CACHE_HOME", "relative");
#endif
  constexpr char kOverride[] = "AGNI_INTERNAL_CACHE_SECRET_FILE";
  Set(kOverride, (root / "custom" / "key").string());
  CheckPath(root, fs::path("custom") / "key");
  Set(kOverride, "relative/file");
  CheckRejected(
      "AGNI_INTERNAL_CACHE_SECRET_FILE must be an absolute file path");
  Unset(kOverride);
#ifdef _WIN32
  CheckRejected(
      "cannot locate the cache key: LOCALAPPDATA is not an absolute path");
  Set("LOCALAPPDATA", root.string());
#else
  CheckRejected("cannot locate the cache key: HOME is not an absolute path");
  Set("HOME", root.string());
  CheckPath(root / ".cache", fs::path("agni") / "cache-key");
  Set("XDG_CACHE_HOME", root.string());
#endif
  CheckPath(root, fs::path("agni") / "cache-key");
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
