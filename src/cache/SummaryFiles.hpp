#pragma once

#include <expected>
#include <filesystem>
#include <optional>

#include "base/Digest.hpp"
#include "model/BodySummary.hpp"
#include "model/SummaryStale.hpp"

namespace Agni
{

// Returns SummaryStale if either file is missing or invalid.
[[nodiscard]]
auto ReadSummariesChecked(const Digest& secret, const std::filesystem::path& file,
                          const std::filesystem::path& sizeFile) -> std::expected<SummaryFile, SummaryStale>;
auto ReadSummaries(const Digest& secret, const std::filesystem::path& file, const std::filesystem::path& sizeFile)
    -> std::optional<SummaryFile>;

} // namespace Agni
