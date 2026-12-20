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

bool DaemonLookupStatIndex(
    const std::filesystem::path& file, const Digest& secret,
    std::unordered_map<std::string, StatIndexEntry>& out);
void DaemonStoreStatIndex(
    const std::filesystem::path& file, const Digest& secret,
    const std::unordered_map<std::string, StatIndexEntry>& entries);

// --- 3. In-memory SummaryFile & SummaryReachMap Cache ---

std::optional<SummaryFile> DaemonLookupSummaryFile(
    const std::filesystem::path& file, const Digest& secret);
void DaemonStoreSummaryFile(const std::filesystem::path& file,
                            const Digest& secret, const SummaryFile& summary);

std::optional<SummaryReachMap> DaemonLookupSummaryReach(
    const std::filesystem::path& file, const Digest& secret);
void DaemonStoreSummaryReach(const std::filesystem::path& file,
                             const Digest& secret,
                             const SummaryReachMap& reach);

}  // namespace crux

#endif  // AGNI_SRC_DAEMON_METADATA_CACHE_H_
