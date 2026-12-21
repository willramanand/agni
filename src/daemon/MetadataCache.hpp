#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>

#include "base/Digest.hpp"
#include "cache/StatIndex.hpp"
#include "model/BodySummary.hpp"
#include "partition/Reachability.hpp"

namespace Agni
{

// --- 2. In-memory StatIndex Cache ---

auto DaemonLookupStatIndex(const std::filesystem::path& file, const Digest& secret,
                           std::unordered_map<std::string, StatIndexEntry>& out) -> bool;
void DaemonStoreStatIndex(const std::filesystem::path& file, const Digest& secret,
                          const std::unordered_map<std::string, StatIndexEntry>& entries);

// --- 3. In-memory SummaryFile & SummaryReachMap Cache ---

auto DaemonLookupSummaryFile(const std::filesystem::path& file, const Digest& secret) -> std::optional<SummaryFile>;
void DaemonStoreSummaryFile(const std::filesystem::path& file, const Digest& secret, const SummaryFile& summary);

auto DaemonLookupSummaryReach(const std::filesystem::path& file, const Digest& secret)
    -> std::optional<SummaryReachMap>;
void DaemonStoreSummaryReach(const std::filesystem::path& file, const Digest& secret, const SummaryReachMap& reach);

} // namespace Agni
