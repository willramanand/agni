#ifndef AGNI_SRC_PLATFORM_CACHE_LOCATION_H_
#define AGNI_SRC_PLATFORM_CACHE_LOCATION_H_

#include <expected>
#include <filesystem>
#include <string>

namespace crux {

// The secret's location split for RequireNoLinks: `base` is trusted (the user's
// own cache root, or the test override's grandparent); every entry of
// `relative` below it is checked.
struct CacheKeyLocation {
  std::filesystem::path base, relative;
};

[[nodiscard]] std::expected<CacheKeyLocation, std::string> TryLocateCacheKey();
// Wave R6: remove once callers use Try*
CacheKeyLocation LocateCacheKey();
// Where the per-user cache secret lives: %LOCALAPPDATA%\agni\cache-key on
// Windows, $XDG_CACHE_HOME/agni/cache-key (absolute XDG_CACHE_HOME, else
// ~/.cache) elsewhere. The test-only AGNI_INTERNAL_CACHE_SECRET_FILE (an
// absolute path) overrides it.
[[nodiscard]] std::expected<std::filesystem::path, std::string>
TryCacheSecretPath();
// Wave R6: remove once callers use Try*
std::filesystem::path CacheSecretPath();

}  // namespace crux

#endif  // AGNI_SRC_PLATFORM_CACHE_LOCATION_H_
