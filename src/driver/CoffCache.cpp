#include "driver/CoffCache.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Daemon.hpp"
#include "daemon/DaemonCache.hpp"
#include "link/CoffInspection.hpp"
#include "platform/Files.hpp"

namespace Agni
{
namespace
{
auto StringHeapBytes(const std::string& text) noexcept -> std::uint64_t
{
    static const std::size_t k_SsoCapacity = std::string{}.capacity();
    const std::size_t k_Cap = text.capacity();
    return k_Cap > k_SsoCapacity ? static_cast<std::uint64_t>(k_Cap) + 1ULL : 0ULL;
}

auto SymbolListBytes(const std::vector<std::string>& symbols) noexcept -> std::uint64_t
{
    std::uint64_t bytes =
        static_cast<std::uint64_t>(symbols.capacity()) * static_cast<std::uint64_t>(sizeof(std::string));
    for (const auto& symbol : symbols)
    {
        bytes += StringHeapBytes(symbol);
    }
    return bytes;
}

auto SummaryStorageBytes(const CoffSymbolSummary& summary) noexcept -> std::uint64_t
{
    return static_cast<std::uint64_t>(sizeof(CoffSymbolSummary)) + SymbolListBytes(summary.m_DefinedCode) +
           SymbolListBytes(summary.m_DefinedData) + SymbolListBytes(summary.m_Undefined);
}

struct CoffSummaryCache
{
    std::mutex m_Mu;
    std::unordered_map<std::string, CoffSymbolSummary> m_Entries;
    std::uint64_t m_KeyBytes = 0;
    std::uint64_t m_EntryBytes = 0;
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
            m_EntryBytes = 0;
        }
        const auto [k_It, k_Inserted] = m_Entries.emplace(key, summary);
        if (k_Inserted)
        {
            m_KeyBytes += static_cast<std::uint64_t>(sizeof(std::string)) + StringHeapBytes(k_It->first);
            m_EntryBytes += SummaryStorageBytes(k_It->second);
        }
    }
    void Evict()
    {
        const std::lock_guard<std::mutex> k_Lock(m_Mu);
        m_Entries.clear();
        m_KeyBytes = 0;
        m_EntryBytes = 0;
    }
    auto Stats() -> std::pair<std::uint64_t, std::uint64_t>
    {
        const std::lock_guard<std::mutex> k_Lock(m_Mu);
        const auto k_Count = static_cast<std::uint64_t>(m_Entries.size());
        return {k_Count, m_EntryBytes + m_KeyBytes};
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
