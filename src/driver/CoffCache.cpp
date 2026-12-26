#include "driver/CoffCache.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

#include "Daemon.hpp"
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
    std::uint64_t m_KeyBytes = 0;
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
            m_KeyBytes = 0;
        }
        const auto [k_It, k_Inserted] = m_Entries.emplace(key, summary);
        if (k_Inserted)
        {
            m_KeyBytes += static_cast<std::uint64_t>(key.size());
        }
    }
    void Evict()
    {
        const std::lock_guard<std::mutex> k_Lock(m_Mu);
        m_Entries.clear();
        m_KeyBytes = 0;
    }
    auto Stats() -> std::pair<std::uint64_t, std::uint64_t>
    {
        const std::lock_guard<std::mutex> k_Lock(m_Mu);
        const auto k_Count = static_cast<std::uint64_t>(m_Entries.size());
        return {k_Count, k_Count * 512ULL + m_KeyBytes};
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
                       DaemonRegisterExtraStatsHook(DaemonCacheOwner::StatIndex,
                                                    []() -> std::pair<std::uint64_t, std::uint64_t>
                                                    {
                                                        return SummaryCache().Stats();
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
    if (k_Ok && !cacheKey.empty() &&
        (!DaemonIsServerProcess() || DaemonIsOwnerRetentionEnabled(DaemonCacheOwner::StatIndex)))
    {
        SummaryCache().Put(cacheKey, out);
    }
    return k_Ok;
}

} // namespace Agni
