#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <list>
#include <optional>
#include <unordered_map>
#include <utility>

namespace Agni
{

// Generic bounded segmented LRU cache (Probationary + Protected segments, protected cap = 80%
// when maxEntries >= 2) with entry-count and byte-budget limits (not internally locked; callers
// hold a mutex when shared across threads).
template <typename Key, typename Value>
class DaemonLru
{
public:
    struct PutResult
    {
        bool m_Admitted = false;
        uint64_t m_EvictedCount = 0;
        uint64_t m_EvictedBytes = 0;
    };

    DaemonLru(size_t maxEntries, size_t maxBytes) : m_MaxEntries(maxEntries), m_MaxBytes(maxBytes)
    {
    }

    auto PutTracked(const Key& key, Value value, size_t bytes) -> PutResult
    {
        PutResult result;
        if (m_MaxEntries == 0 || (m_MaxBytes > 0 && bytes > m_MaxBytes))
        {
            return result;
        }
        if (const auto k_It = m_Map.find(key); k_It != m_Map.end())
        {
            EraseIterator(k_It);
        }
        while (Size() > 0 && (Size() >= m_MaxEntries ||
                              (m_MaxBytes > 0 && (m_TotalBytes > m_MaxBytes || bytes > m_MaxBytes - m_TotalBytes))))
        {
            size_t evictedBytes = 0;
            if (!EvictOldest(&evictedBytes))
            {
                break;
            }
            ++result.m_EvictedCount;
            result.m_EvictedBytes += static_cast<uint64_t>(evictedBytes);
        }
        m_Probationary.push_front(Node{key, std::move(value), bytes, Segment::Probationary});
        m_Map.emplace(key, m_Probationary.begin());
        m_TotalBytes += bytes;
        result.m_Admitted = true;
        return result;
    }

    void Put(const Key& key, Value value, size_t bytes)
    {
        (void)PutTracked(key, std::move(value), bytes);
    }

    auto Get(const Key& key, bool* promotedOut = nullptr) -> Value*
    {
        if (promotedOut != nullptr)
        {
            *promotedOut = false;
        }
        const auto k_It = m_Map.find(key);
        if (k_It == m_Map.end())
        {
            return nullptr;
        }
        if (k_It->second->m_Segment == Segment::Protected)
        {
            m_Protected.splice(m_Protected.begin(), m_Protected, k_It->second);
            return &k_It->second->m_Value;
        }

        const size_t k_ProtMaxEntries = ProtectedMaxEntries();
        const size_t k_ProtMaxBytes = ProtectedMaxBytes();
        const bool k_CanPromote = k_ProtMaxEntries > 0 && (m_MaxBytes == 0 || k_It->second->m_Bytes <= k_ProtMaxBytes);
        if (k_CanPromote)
        {
            k_It->second->m_Segment = Segment::Protected;
            m_ProtectedBytes += k_It->second->m_Bytes;
            m_Protected.splice(m_Protected.begin(), m_Probationary, k_It->second);
            DemoteProtectedToFit();
            if (promotedOut != nullptr)
            {
                *promotedOut = true;
            }
        }
        else
        {
            m_Probationary.splice(m_Probationary.begin(), m_Probationary, k_It->second);
        }
        return &k_It->second->m_Value;
    }

    auto Take(const Key& key) -> std::optional<Value>
    {
        const auto k_It = m_Map.find(key);
        if (k_It == m_Map.end())
        {
            return std::nullopt;
        }
        Value out = std::move(k_It->second->m_Value);
        EraseIterator(k_It);
        return out;
    }

    auto Erase(const Key& key) -> bool
    {
        const auto k_It = m_Map.find(key);
        if (k_It == m_Map.end())
        {
            return false;
        }
        EraseIterator(k_It);
        return true;
    }

    auto EvictOldest(size_t* evictedBytesOut = nullptr) -> bool
    {
        if (!m_Probationary.empty())
        {
            const auto& back = m_Probationary.back();
            const size_t k_Bytes = back.m_Bytes;
            m_TotalBytes -= k_Bytes;
            m_Map.erase(back.m_Key);
            m_Probationary.pop_back();
            if (evictedBytesOut != nullptr)
            {
                *evictedBytesOut = k_Bytes;
            }
            return true;
        }
        if (!m_Protected.empty())
        {
            const auto& back = m_Protected.back();
            const size_t k_Bytes = back.m_Bytes;
            m_TotalBytes -= k_Bytes;
            m_ProtectedBytes -= k_Bytes;
            m_Map.erase(back.m_Key);
            m_Protected.pop_back();
            if (evictedBytesOut != nullptr)
            {
                *evictedBytesOut = k_Bytes;
            }
            return true;
        }
        return false;
    }

    void Clear()
    {
        m_Probationary.clear();
        m_Protected.clear();
        m_Map.clear();
        m_TotalBytes = 0;
        m_ProtectedBytes = 0;
    }

    void SetLimits(size_t maxEntries, size_t maxBytes)
    {
        m_MaxEntries = maxEntries;
        m_MaxBytes = maxBytes;
        DemoteProtectedToFit();
    }

    [[nodiscard]]
    auto EntryBytes(const Key& key) const -> size_t
    {
        const auto k_It = m_Map.find(key);
        return k_It == m_Map.end() ? size_t{0} : k_It->second->m_Bytes;
    }

    [[nodiscard]]
    auto Size() const noexcept -> size_t
    {
        return m_Probationary.size() + m_Protected.size();
    }

    [[nodiscard]]
    auto TotalBytes() const noexcept -> size_t
    {
        return m_TotalBytes;
    }

    [[nodiscard]]
    auto ProbationarySize() const noexcept -> size_t
    {
        return m_Probationary.size();
    }

    [[nodiscard]]
    auto ProtectedSize() const noexcept -> size_t
    {
        return m_Protected.size();
    }

private:
    enum class Segment : uint8_t
    {
        Probationary = 0,
        Protected = 1,
    };

    // NOLINTNEXTLINE(bugprone-exception-escape): Value move may allocate on MSVC
    struct Node
    {
        Key m_Key;
        Value m_Value;
        size_t m_Bytes = 0;
        Segment m_Segment = Segment::Probationary;
    };

    using ListIt = typename std::list<Node>::iterator;
    using MapIt = typename std::unordered_map<Key, ListIt>::iterator;

    [[nodiscard]]
    auto ProtectedMaxEntries() const noexcept -> size_t
    {
        if (m_MaxEntries < 2)
        {
            return 0;
        }
        const size_t k_Share = (m_MaxEntries / 5) * 4 + ((m_MaxEntries % 5) * 4) / 5;
        return std::max<size_t>(1, k_Share);
    }

    [[nodiscard]]
    auto ProtectedMaxBytes() const noexcept -> size_t
    {
        if (m_MaxBytes == 0)
        {
            return 0;
        }
        return (m_MaxBytes / 5) * 4 + ((m_MaxBytes % 5) * 4) / 5;
    }

    void DemoteProtectedToFit()
    {
        const size_t k_ProtMaxEntries = ProtectedMaxEntries();
        const size_t k_ProtMaxBytes = ProtectedMaxBytes();
        while (!m_Protected.empty() &&
               (m_Protected.size() > k_ProtMaxEntries || (m_MaxBytes > 0 && m_ProtectedBytes > k_ProtMaxBytes)))
        {
            const auto k_It = std::prev(m_Protected.end());
            k_It->m_Segment = Segment::Probationary;
            m_ProtectedBytes -= k_It->m_Bytes;
            m_Probationary.splice(m_Probationary.begin(), m_Protected, k_It);
        }
    }

    void EraseIterator(const MapIt& mapIt)
    {
        const ListIt k_NodeIt = mapIt->second;
        m_TotalBytes -= k_NodeIt->m_Bytes;
        if (k_NodeIt->m_Segment == Segment::Protected)
        {
            m_ProtectedBytes -= k_NodeIt->m_Bytes;
            m_Protected.erase(k_NodeIt);
        }
        else
        {
            m_Probationary.erase(k_NodeIt);
        }
        m_Map.erase(mapIt);
    }

    size_t m_MaxEntries = 0;
    size_t m_MaxBytes = 0;
    size_t m_TotalBytes = 0;
    size_t m_ProtectedBytes = 0;
    std::list<Node> m_Probationary;
    std::list<Node> m_Protected;
    std::unordered_map<Key, ListIt> m_Map;
};

} // namespace Agni
