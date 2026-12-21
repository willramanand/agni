#include "driver/CoffCache.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

#include "daemon/DaemonCache.hpp"
#include "link/CoffInspection.hpp"
#include "platform/Files.hpp"

namespace Agni
{
namespace
{
struct CoffSummaryCache
{
    std::mutex m_Mu;
    std::unordered_map<std::string, CoffSymbolSummary> m_Entries;
    static constexpr std::size_t k_MaxEntries = 512;

    auto Get(const std::string& key) -> std::optional<CoffSymbolSummary>
    {
        const std::lock_guard<std::mutex> k_Lock(m_Mu);
        const auto k_It = m_Entries.find(key);
        if (k_It == m_Entries.end())
        {
            return std::nullopt;
        }
        return k_It->second;
    }
    void Put(const std::string& key, const CoffSymbolSummary& summary)
    {
        const std::lock_guard<std::mutex> k_Lock(m_Mu);
        if (m_Entries.size() >= k_MaxEntries)
        {
            m_Entries.clear();
        }
        m_Entries.emplace(key, summary);
    }
    void Evict()
    {
        const std::lock_guard<std::mutex> k_Lock(m_Mu);
        m_Entries.clear();
    }
};

auto SummaryCache() -> CoffSummaryCache&
{
    static CoffSummaryCache cache;
    static std::once_flag once;
    std::call_once(once,
                   []
                   {
                       DaemonRegisterExtraEvictHook(
                           []
                           {
                               SummaryCache().Evict();
                           });
                   });
    return cache;
}

} // namespace

auto InspectCachedCoff(const std::string& cacheKey, const std::filesystem::path& path, std::uint64_t maxBytes,
                       bool isArchive, CoffSymbolSummary& out) -> bool
{
    if (!cacheKey.empty())
    {
        if (auto hit = SummaryCache().Get(cacheKey))
        {
            out = std::move(*hit);
            return true;
        }
    }
    const auto k_Read = ReadBounded(path, static_cast<std::size_t>(maxBytes));
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return false;
    }
    const bool k_Ok = isArchive ? InspectCoffArchive(k_Read.m_Text, out) : InspectCoffObject(k_Read.m_Text, out);
    if (k_Ok && !cacheKey.empty())
    {
        SummaryCache().Put(cacheKey, out);
    }
    return k_Ok;
}

} // namespace Agni
