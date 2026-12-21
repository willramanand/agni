#pragma once

#include <cstddef>
#include <list>
#include <optional>
#include <unordered_map>
#include <utility>

namespace Agni
{

// Generic bounded LRU cache with both entry-count and byte-budget limits (not
// internally locked; callers hold a mutex when shared across threads).
template <typename Key, typename Value>
class DaemonLru
{
public:
    DaemonLru(size_t maxEntries, size_t maxBytes) : m_MaxEntries(maxEntries), m_MaxBytes(maxBytes)
    {
    }

    void Put(const Key& key, Value value, size_t bytes)
    {
        if (m_MaxEntries == 0 || (m_MaxBytes > 0 && bytes > m_MaxBytes))
        {
            return;
        }
        if (const auto k_It = m_Map.find(key); k_It != m_Map.end())
        {
            m_TotalBytes -= k_It->second->m_Bytes;
            m_Order.erase(k_It->second);
            m_Map.erase(k_It);
        }
        while (!m_Order.empty() &&
               (m_Order.size() >= m_MaxEntries || (m_MaxBytes > 0 && m_TotalBytes + bytes > m_MaxBytes)))
        {
            const auto& back = m_Order.back();
            m_TotalBytes -= back.m_Bytes;
            m_Map.erase(back.m_Key);
            m_Order.pop_back();
        }
        m_Order.push_front(Node{key, std::move(value), bytes});
        m_Map.emplace(key, m_Order.begin());
        m_TotalBytes += bytes;
    }

    auto Get(const Key& key) -> Value*
    {
        const auto k_It = m_Map.find(key);
        if (k_It == m_Map.end())
        {
            return nullptr;
        }
        m_Order.splice(m_Order.begin(), m_Order, k_It->second);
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
        m_TotalBytes -= k_It->second->m_Bytes;
        m_Order.erase(k_It->second);
        m_Map.erase(k_It);
        return out;
    }

    auto Erase(const Key& key) -> bool
    {
        const auto k_It = m_Map.find(key);
        if (k_It == m_Map.end())
        {
            return false;
        }
        m_TotalBytes -= k_It->second->m_Bytes;
        m_Order.erase(k_It->second);
        m_Map.erase(k_It);
        return true;
    }

    void Clear()
    {
        m_Order.clear();
        m_Map.clear();
        m_TotalBytes = 0;
    }

    [[nodiscard]]
    auto Size() const noexcept -> size_t
    {
        return m_Order.size();
    }
    [[nodiscard]]
    auto TotalBytes() const noexcept -> size_t
    {
        return m_TotalBytes;
    }

private:
    // NOLINTNEXTLINE(bugprone-exception-escape): Value move may allocate on MSVC
    struct Node
    {
        Key m_Key;
        Value m_Value;
        size_t m_Bytes = 0;
    };
    size_t m_MaxEntries = 0;
    size_t m_MaxBytes = 0;
    size_t m_TotalBytes = 0;
    std::list<Node> m_Order;
    std::unordered_map<Key, typename std::list<Node>::iterator> m_Map;
};

} // namespace Agni
