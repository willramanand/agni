#ifndef AGNI_SRC_PLATFORM_CACHE_LOCATION_H_
#define AGNI_SRC_PLATFORM_CACHE_LOCATION_H_

#include <expected>
#include <filesystem>
#include <string>

namespace Agni {

// The secret's location split for RequireNoLinks: `base` is trusted (the user's
// own cache root, or the test override's grandparent); every entry of
// `relative` below it is checked.
struct CacheKeyLocation {
  std::filesystem::path base, relative;
};

[[nodiscard]] std::expected<CacheKeyLocation, std::string> TryLocateCacheKey();
// Where the per-user cache secret lives: %LOCALAPPDATA%\agni\cache-key on
// Windows, $XDG_CACHE_HOME/agni/cache-key (absolute XDG_CACHE_HOME, else
// ~/.cache) elsewhere. The test-only AGNI_INTERNAL_CACHE_SECRET_FILE (an
// absolute path) overrides it.
[[nodiscard]] std::expected<std::filesystem::path, std::string>
TryCacheSecretPath();

}  // namespace Agni

#endif  // AGNI_SRC_PLATFORM_CACHE_LOCATION_H_
