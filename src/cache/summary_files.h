#ifndef AGNI_SRC_CACHE_SUMMARY_FILES_H_
#define AGNI_SRC_CACHE_SUMMARY_FILES_H_

#include <filesystem>
#include <optional>

#include "base/digest.h"
#include "cache/summary_records.h"

namespace crux {

// Throws SummaryStale if either file is missing or invalid.
SummaryFile read_summaries_checked(const Digest& secret,
                                   const std::filesystem::path& file,
                                   const std::filesystem::path& size_file);
std::optional<SummaryFile> read_summaries(
    const Digest& secret, const std::filesystem::path& file,
    const std::filesystem::path& size_file);

}  // namespace crux

#endif  // AGNI_SRC_CACHE_SUMMARY_FILES_H_
