#pragma once
#include <cstdint>
#include <filesystem>
#include <string>

namespace Agni
{
struct CoffSymbolSummary;

// Reuse successful symbol summaries across daemon requests. Empty keys
// force a bounded read without publishing a cache entry.
auto InspectCachedCoff(const std::string& cacheKey, const std::filesystem::path& path, std::uint64_t maxBytes,
                       bool isArchive, CoffSymbolSummary& out) -> bool;
} // namespace Agni
