#include "source/SourceLimits.hpp"

#include <atomic>
#include <string>

#include "platform/InputLimits.hpp"

namespace Agni
{

namespace
{
std::atomic<size_t> g_ConfiguredErrorLimit{k_DefaultErrorLimit};
std::atomic<size_t> g_ConfiguredBorrowWorkScale{k_DefaultBorrowWorkScale};
} // namespace
void SetBorrowWorkScale(size_t scale)
{
    g_ConfiguredBorrowWorkScale.store(scale, std::memory_order_relaxed);
}
auto BorrowWorkScale() -> size_t
{
    return g_ConfiguredBorrowWorkScale.load(std::memory_order_relaxed);
}
void SetErrorLimit(size_t limit)
{
    g_ConfiguredErrorLimit.store(limit, std::memory_order_relaxed);
}
auto ErrorLimit() -> size_t
{
    return g_ConfiguredErrorLimit.load(std::memory_order_relaxed);
}
auto ErrorLimitNote(size_t limit) -> std::string
{
    return "stopped after " + std::to_string(limit) +
           " errors in this file; raise or disable the cutoff with --error-limit "
           "N "
           "(0 = unlimited)";
}

auto SourceSizeLimit() -> size_t
{
    static const size_t k_Limit = ReadLoweredLimit("AGNI_INTERNAL_SOURCE_LIMIT", k_SourceSizeRepresentationLimit);
    return k_Limit;
}
auto EmbedSizeLimit() -> size_t
{
    static const size_t k_Limit = ReadLoweredLimit("AGNI_INTERNAL_EMBED_LIMIT", k_EmbedSizeRepresentationLimit);
    return k_Limit;
}
auto EmbedDirSizeLimit() -> size_t
{
    static const size_t k_Limit = ReadLoweredLimit("AGNI_INTERNAL_EMBED_DIR_LIMIT", k_EmbedDirSizeCeiling);
    return k_Limit;
}
auto EmbedDirFileLimit() -> size_t
{
    static const size_t k_Limit = ReadLoweredLimit("AGNI_INTERNAL_EMBED_DIR_MAX_FILES", k_EmbedDirFileCeiling);
    return k_Limit;
}
auto SourceSizeLimitText() -> std::string
{
    return "the per-file source limit of " + std::to_string(SourceSizeLimit()) + " bytes (line and column are 32-bit)";
}

} // namespace Agni
