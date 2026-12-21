#include "cache/SummaryFiles.hpp"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <limits>
#include <optional>

#include "base/Digest.hpp"
#include "cache/SummaryFormat.hpp"
#include "cache/SummaryLimits.hpp"
#include "model/BodySummary.hpp"
#include "model/SummaryStale.hpp"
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
  if (sized.m_Status != BoundedRead::Status::Ok) {
    return std::nullopt;
  }
  const auto size = ParseSummarySize(secret, sized.m_Text);
  if (!size || *size > std::numeric_limits<size_t>::max()) {
    return std::nullopt;
  }
  const auto bound = static_cast<size_t>(*size);
  const auto read = ReadBounded(file, bound);
  if (read.m_Status != BoundedRead::Status::Ok || read.m_Text.size() != bound) {
    return std::nullopt;
  }
  return ParseSummaries(secret, read.m_Text, bound);
}

}  // namespace Agni
