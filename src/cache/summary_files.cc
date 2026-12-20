#include "cache/summary_files.h"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <limits>
#include <optional>

#include "base/Digest.hpp"
#include "cache/summary_format.h"
#include "cache/summary_limits.h"
#include "model/body_summary.h"
#include "model/summary_stale.h"
#include "platform/Files.hpp"

namespace Agni {

std::expected<SummaryFile, SummaryStale> ReadSummariesChecked(
    const Digest& secret, const std::filesystem::path& file,
    const std::filesystem::path& size_file) {
  auto read = ReadSummaries(secret, file, size_file);
  if (!read) {
    return std::unexpected(SummaryStale{});
  }
  return *read;
}

std::optional<SummaryFile> ReadSummaries(
    const Digest& secret, const std::filesystem::path& file,
    const std::filesystem::path& size_file) {
  const auto sized = ReadBounded(size_file, kSummarySizeFileBound);
  if (sized.status != BoundedRead::kOk) {
    return std::nullopt;
  }
  const auto size = ParseSummarySize(secret, sized.text);
  if (!size || *size > std::numeric_limits<size_t>::max()) {
    return std::nullopt;
  }
  const auto bound = static_cast<size_t>(*size);
  const auto read = ReadBounded(file, bound);
  if (read.status != BoundedRead::kOk || read.text.size() != bound) {
    return std::nullopt;
  }
  return ParseSummaries(secret, read.text, bound);
}

}  // namespace Agni
