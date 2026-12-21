#pragma once

#include <expected>
#include <string>

#include "base/Digest.hpp"

namespace Agni
{

// The 32-byte per-user secret that keys build-cache MACs (D39). Reads
// CacheSecretPath() when it holds exactly 32 bytes; otherwise (missing, or any
// other size) draws a fresh secret from the OS CSPRNG, writes it to a unique
// owner-only temp file next to it and publishes it by rename. A concurrent
// creator that loses the race re-reads the winner's file. Refuses (error
// string) a directory chain below the trusted base that holds a symbolic link
// or junction, or a key path that is not a regular file.
[[nodiscard]]
auto LoadOrCreateCacheSecret() -> std::expected<Digest, std::string>;

} // namespace Agni
