#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "base/Digest.hpp"
#include "partition/Reachability.hpp"

namespace Agni
{

struct BodySummaries;
struct Program;

// Verifies MAC/size bounds and parses a `summaries.reach` payload; returns
// nullopt if malformed.
auto ParseSummaryReach(const Digest& secret, std::string_view bytes, size_t maxBytes) -> std::optional<SummaryReachMap>;

// Reads and MAC-verifies `<cache>/summaries.reach`; returns nullopt if missing,
// unreadable, or malformed/unauthenticated.
auto ReadSummaryReach(const Digest& secret, const std::filesystem::path& file, size_t maxBytes)
    -> std::optional<SummaryReachMap>;

// Formats and MAC-signs `summaries.reach` for every non-tainted unit of
// `program`.
auto FormatSummaryReach(const Digest& secret, const Program& program, const BodySummaries& summaries,
                        const SummaryReachMap* previous) -> std::string;

} // namespace Agni
