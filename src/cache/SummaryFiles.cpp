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

namespace Agni
{

auto ReadSummariesChecked(const Digest& secret, const std::filesystem::path& file,
                          const std::filesystem::path& sizeFile) -> std::expected<SummaryFile, SummaryStale>
{
    auto read = ReadSummaries(secret, file, sizeFile);
    if (!read)
    {
        return std::unexpected(SummaryStale{});
    }
    return *read;
}

auto ReadSummaries(const Digest& secret, const std::filesystem::path& file, const std::filesystem::path& sizeFile)
    -> std::optional<SummaryFile>
{
    const auto k_Sized = ReadBounded(sizeFile, k_SummarySizeFileBound);
    if (k_Sized.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    const auto k_Size = ParseSummarySize(secret, k_Sized.m_Text);
    if (!k_Size || *k_Size > std::numeric_limits<size_t>::max())
    {
        return std::nullopt;
    }
    const auto k_Bound = static_cast<size_t>(*k_Size);
    const auto k_Read = ReadBounded(file, k_Bound);
    if (k_Read.m_Status != BoundedRead::Status::Ok || k_Read.m_Text.size() != k_Bound)
    {
        return std::nullopt;
    }
    return ParseSummaries(secret, k_Read.m_Text, k_Bound);
}

} // namespace Agni
