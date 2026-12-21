#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>

#include "base/Digest.hpp"
#include "cache/StatIndex.hpp"
#include "model/BodySummary.hpp"
#include "partition/Reachability.hpp"

namespace Agni {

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

}  // namespace Agni
