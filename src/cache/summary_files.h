#ifndef AGNI_SRC_CACHE_SUMMARY_FILES_H_
#define AGNI_SRC_CACHE_SUMMARY_FILES_H_

#include <expected>
#include <filesystem>
#include <optional>

#include "base/Digest.hpp"
#include "model/body_summary.h"
#include "model/summary_stale.h"

namespace Agni {

// Returns SummaryStale if either file is missing or invalid.
[[nodiscard]] std::expected<SummaryFile, SummaryStale> ReadSummariesChecked(
    const Digest& secret, const std::filesystem::path& file,
    const std::filesystem::path& size_file);
std::optional<SummaryFile> ReadSummaries(
    const Digest& secret, const std::filesystem::path& file,
    const std::filesystem::path& size_file);

}  // namespace Agni

#endif  // AGNI_SRC_CACHE_SUMMARY_FILES_H_
