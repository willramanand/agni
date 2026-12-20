#include "base/Interner.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <ostream>
#include <string>
#include <string_view>

namespace Agni
{
namespace
{

auto ReadU64Unaligned(const char* p) noexcept -> uint64_t
{
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

auto Mix64(uint64_t k) noexcept -> uint64_t
{
    k ^= k >> 33U;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33U;
    k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33U;
    return k;
}

// Fast 64-bit hash with strong avalanche across both top 6 bits (shard) and low
// 12 bits (TLS).
auto HashString64(std::string_view sv) noexcept -> uint64_t
{
    const char* data = sv.data();
    size_t len = sv.size();
    uint64_t h = 0x9e3779b97f4a7c15ULL ^ (static_cast<uint64_t>(len) * 0xbf58476d1ce4e5b9ULL);
    while (len >= 8)
    {
        const uint64_t k_W = ReadU64Unaligned(data);
        h ^= Mix64(k_W);
        h = (h << 27U) | (h >> 37U);
        h = h * 5ULL + 0x52dce729ULL;
        data += 8;
        len -= 8;
    }
    uint64_t tail = 0;
    for (size_t i = 0; i < len; ++i)
    {
        tail |= static_cast<uint64_t>(static_cast<unsigned char>(data[i])) << (8 * i);
    }
    h ^= tail;
    return Mix64(h);
}

struct TlsCacheSlot
{
    uint64_t m_Hash64 = 0;
    uint32_t m_Len = 0;
    SymbolId m_Id = 0;
};

[[noreturn]]
void FailFatal(const char* message) noexcept
{
    std::fputs(message, stderr);
    std::fflush(stderr);
    std::abort();
}

} // namespace

auto StringInterner::SvHash::operator()(std::string_view sv) const noexcept -> size_t
{
    return static_cast<size_t>(HashString64(sv));
}

auto StringInterner::EmptyString() noexcept -> const std::string&
{
    static const std::string* const k_Empty = []() noexcept -> const std::string*
    {
        std::unique_ptr<std::string> ptr(new (std::nothrow) std::string());
        if (!ptr)
        {
            FailFatal("fatal error: failed to allocate interner empty string\n");
        }
        return ptr.release();
    }();
    return *k_Empty;
}

auto StringInterner::Instance() noexcept -> StringInterner&
{
    // Immortal singleton: avoids static destruction order issues while remaining
    // reachable from a static pointer root for leak sanitizers.
    static StringInterner* const k_Inst = []() noexcept -> StringInterner*
    {
        std::unique_ptr<StringInterner> ptr(new (std::nothrow) StringInterner(true));
        if (!ptr)
        {
            FailFatal("fatal error: failed to allocate StringInterner singleton\n");
        }
        return ptr.release();
    }();
    return *k_Inst;
}

StringInterner::StringInterner(bool isSingleton)
    : m_IsSingleton(isSingleton), m_OwnedPages(std::make_unique<std::array<std::unique_ptr<Page>, k_MaxPages>>()),
      m_Pages(std::make_unique<std::array<std::atomic<Page*>, k_MaxPages>>())
{
    for (auto& p : *m_Pages)
    {
        p.store(nullptr, std::memory_order_relaxed);
    }
    SeedBuiltins();
}

StringInterner::~StringInterner()
{
    if (m_IsSingleton)
    {
        return;
    }
    // Clear shard maps before freeing backing pages because shard keys are
    // string_views into Page::slots strings.
    for (auto& shard : m_Shards)
    {
        shard.m_Map.clear();
    }
    m_OwnedPages.reset();
}

void StringInterner::SeedBuiltins()
{
    auto ownedPage0 = std::make_unique<Page>();
    Page* const k_Page0 = ownedPage0.get();
    k_Page0->m_Slots[k_EmptySymbolId] = "";
    static constexpr const char* k_Builtins[k_BuiltinSymbolCount] = {
        "void", "bool", "i8",  "i16",  "i32", "i64", "i128", "u8",    "u16",   "u32",
        "u64",  "u128", "f16", "bf16", "f32", "f64", "char", "isize", "usize",
    };
    for (uint32_t i = 0; i < k_BuiltinSymbolCount; ++i)
    {
        const SymbolId k_Id = i + 1;
        k_Page0->m_Slots[k_Id] = k_Builtins[i];
    }
    (*m_OwnedPages)[0] = std::move(ownedPage0);
    (*m_Pages)[0].store(k_Page0, std::memory_order_release);
    m_NextId.store(k_BuiltinSymbolCount + 1, std::memory_order_release);
    m_PublishedCount.store(k_BuiltinSymbolCount + 1, std::memory_order_release);
    for (uint32_t i = 0; i < k_BuiltinSymbolCount; ++i)
    {
        const SymbolId k_Id = i + 1;
        const std::string_view k_Sv(k_Page0->m_Slots[k_Id]);
        const uint64_t k_H = HashString64(k_Sv);
        m_Shards[k_H >> 58U].m_Map.emplace(k_Sv, k_Id);
    }
}

auto StringInterner::EnsurePage(uint32_t pageIdx) -> StringInterner::Page*
{
    Page* page = (*m_Pages)[pageIdx].load(std::memory_order_acquire);
    if (page)
    {
        return page;
    }
    const std::lock_guard<std::mutex> k_Lock(m_PageMu);
    page = (*m_Pages)[pageIdx].load(std::memory_order_relaxed);
    if (!page)
    {
        auto owned = std::make_unique<Page>();
        page = owned.get();
        (*m_OwnedPages)[pageIdx] = std::move(owned);
        (*m_Pages)[pageIdx].store(page, std::memory_order_release);
    }
    return page;
}

auto StringInterner::Intern(std::string_view sv) -> SymbolId
{
    if (sv.empty())
    {
        return k_EmptySymbolId;
    }
    const uint64_t k_H = HashString64(sv);
    thread_local std::array<TlsCacheSlot, k_TlsCacheSize> tlsCache{};
    TlsCacheSlot* tlsSlot = nullptr;
    if (m_IsSingleton)
    {
        tlsSlot = &tlsCache[k_H & (k_TlsCacheSize - 1)];
        if (tlsSlot->m_Id != k_EmptySymbolId && tlsSlot->m_Hash64 == k_H && tlsSlot->m_Len == sv.size() &&
            Str(tlsSlot->m_Id) == sv)
        {
            return tlsSlot->m_Id;
        }
    }

    Shard& shard = m_Shards[k_H >> 58U];
    SymbolId id = k_EmptySymbolId;
    {
        const std::lock_guard<std::mutex> k_Lock(shard.m_Mu);
        if (const auto k_It = shard.m_Map.find(sv); k_It != shard.m_Map.end())
        {
            id = k_It->second;
        }
        else
        {
            uint32_t cur = m_NextId.load(std::memory_order_relaxed);
            for (;;)
            {
                if ((cur >> k_PageShift) >= k_MaxPages)
                {
                    FailFatal("fatal error: string interner symbol capacity exceeded\n");
                }
                if (m_NextId.compare_exchange_weak(cur, cur + 1, std::memory_order_relaxed, std::memory_order_relaxed))
                {
                    id = cur;
                    break;
                }
            }
            const uint32_t k_PageIdx = id >> k_PageShift;
            Page* page = EnsurePage(k_PageIdx);
            std::string& slotStr = page->m_Slots[id & k_PageMask];
            slotStr.assign(sv.data(), sv.size());
            shard.m_Map.emplace(std::string_view(slotStr), id);
            m_PublishedCount.fetch_add(1, std::memory_order_release);
        }
    }

    if (tlsSlot && sv.size() <= UINT32_MAX)
    {
        tlsSlot->m_Hash64 = k_H;
        tlsSlot->m_Len = static_cast<uint32_t>(sv.size());
        tlsSlot->m_Id = id;
    }
    return id;
}

auto operator<<(std::ostream& out, InternedString s) -> std::ostream&
{
    return out << s.Str();
}

} // namespace Agni
