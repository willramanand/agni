#ifndef AGNI_SRC_DRIVER_COFF_CACHE_H_
#define AGNI_SRC_DRIVER_COFF_CACHE_H_
#include <cstdint>
#include <filesystem>
#include <string>

namespace crux {
struct CoffSymbolSummary;

// Reuse successful symbol summaries across daemon requests. Empty keys
// force a bounded read without publishing a cache entry.
bool InspectCachedCoff(const std::string& cache_key,
                       const std::filesystem::path& path,
                       std::uint64_t max_bytes, bool is_archive,
                       CoffSymbolSummary& out);
}  // namespace crux
#endif  // AGNI_SRC_DRIVER_COFF_CACHE_H_
