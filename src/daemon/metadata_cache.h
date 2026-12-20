#ifndef AGNI_SRC_DAEMON_METADATA_CACHE_H_
#define AGNI_SRC_DAEMON_METADATA_CACHE_H_

#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>

#include "base/digest.h"
#include "cache/stat_index.h"
#include "cache/summary_records.h"
#include "partition/reachability.h"

namespace crux {

// --- 2. In-memory StatIndex Cache ---

bool daemon_lookup_stat_index(
    const std::filesystem::path& file, const Digest& secret,
    std::unordered_map<std::string, StatIndexEntry>& out);
void daemon_store_stat_index(
    const std::filesystem::path& file, const Digest& secret,
    const std::unordered_map<std::string, StatIndexEntry>& entries);

// --- 3. In-memory SummaryFile & SummaryReachMap Cache ---

std::optional<SummaryFile> daemon_lookup_summary_file(
    const std::filesystem::path& file, const Digest& secret);
void daemon_store_summary_file(const std::filesystem::path& file,
                               const Digest& secret,
                               const SummaryFile& summary);

std::optional<SummaryReachMap> daemon_lookup_summary_reach(
    const std::filesystem::path& file, const Digest& secret);
void daemon_store_summary_reach(const std::filesystem::path& file,
                                const Digest& secret,
                                const SummaryReachMap& reach);

}  // namespace crux

#endif  // AGNI_SRC_DAEMON_METADATA_CACHE_H_
