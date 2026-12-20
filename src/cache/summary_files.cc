#include "cache/summary_files.h"

#include <cstddef>
#include <exception>
#include <filesystem>
#include <limits>
#include <optional>

#include "base/digest.h"
#include "cache/summary_format.h"
#include "cache/summary_records.h"
#include "model/summary_stale.h"
#include "platform/files.h"

namespace crux {

SummaryFile read_summaries_checked(const Digest& secret,
                                   const std::filesystem::path& file,
                                   const std::filesystem::path& size_file) {
  auto read = read_summaries(secret, file, size_file);
  if (!read) {
    throw SummaryStale{};
  }
  return *read;
}

std::optional<SummaryFile> read_summaries(
    const Digest& secret, const std::filesystem::path& file,
    const std::filesystem::path& size_file) {
  try {
    const auto sized = ReadBounded(size_file, summary_size_file_bound);
    if (sized.status != BoundedRead::kOk) {
      return std::nullopt;
    }
    const auto size = parse_summary_size(secret, sized.text);
    if (!size || *size > std::numeric_limits<size_t>::max()) {
      return std::nullopt;
    }
    const auto bound = static_cast<size_t>(*size);
    const auto read = ReadBounded(file, bound);
    if (read.status != BoundedRead::kOk || read.text.size() != bound) {
      return std::nullopt;
    }
    return parse_summaries(secret, read.text, bound);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

}  // namespace crux
