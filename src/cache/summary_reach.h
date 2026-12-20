#ifndef AGNI_SRC_CACHE_SUMMARY_REACH_H_
#define AGNI_SRC_CACHE_SUMMARY_REACH_H_

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "base/Digest.hpp"
#include "partition/Reachability.hpp"

namespace Agni {

struct BodySummaries;
struct Program;

// Verifies MAC/size bounds and parses a `summaries.reach` payload; returns
// nullopt if malformed.
std::optional<SummaryReachMap> ParseSummaryReach(const Digest& secret,
                                                 std::string_view bytes,
                                                 size_t max_bytes);

// Reads and MAC-verifies `<cache>/summaries.reach`; returns nullopt if missing,
// unreadable, or malformed/unauthenticated.
std::optional<SummaryReachMap> ReadSummaryReach(
    const Digest& secret, const std::filesystem::path& file, size_t max_bytes);

// Formats and MAC-signs `summaries.reach` for every non-tainted unit of
// `program`.
std::string FormatSummaryReach(const Digest& secret, const Program& program,
                               const BodySummaries& summaries,
                               const SummaryReachMap* previous);

}  // namespace Agni

#endif  // AGNI_SRC_CACHE_SUMMARY_REACH_H_
