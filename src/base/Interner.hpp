#pragma once

#include <array>
#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace Agni
{

using SymbolId = uint32_t;

inline constexpr SymbolId k_EmptySymbolId = 0;
inline constexpr SymbolId k_VoidSymbolId = 1;
inline constexpr uint32_t k_BuiltinSymbolCount = 19;

// Maps strings to 32-bit IDs. Zero denotes the empty string. IDs 1 through 19
// match TypeName::builtin_text. Each ID belongs to the table that issued it.
// Pages never move, so references remain valid for the lifetime of the table.
// Publish the ID to readers only after Intern returns. Reads use an acquire
// load. Insertions use a thread-local cache and 64 shared hash shards.
class StringInterner
{
public:
    static constexpr uint32_t k_PageShift = 12;
    static constexpr uint32_t k_PageSize = 1U << k_PageShift; // 4096
    static constexpr uint32_t k_PageMask = k_PageSize - 1;
    static constexpr uint32_t k_MaxPages = 1U << 16U; // 268M symbols
    static constexpr uint32_t k_ShardCount = 64;
    static constexpr uint32_t k_TlsCacheSize = 4096;

    struct Page
    {
        std::array<std::string, k_PageSize> m_Slots;
    };

    StringInterner() : StringInterner(false)
    {
    }
    ~StringInterner();

    StringInterner(const StringInterner&) = delete;
    auto operator=(const StringInterner&) -> StringInterner& = delete;

    static auto Instance() noexcept -> StringInterner&;

    auto Intern(std::string_view sv) -> SymbolId;

    auto Str(SymbolId id) const noexcept -> const std::string&
    {
        const uint32_t k_PageIdx = id >> k_PageShift;
        const uint32_t k_SlotIdx = id & k_PageMask;
        if (k_PageIdx >= k_MaxPages || !m_Pages)
        {
            return EmptyString();
        }
        const Page* page = (*m_Pages)[k_PageIdx].load(std::memory_order_acquire);
        if (!page)
        {
            return EmptyString();
        }
        return page->m_Slots[k_SlotIdx];
    }

    // Number of distinct strings published (including empty string 0 and
    // builtins 1..19).
    auto Size() const noexcept -> uint32_t
    {
        return m_PublishedCount.load(std::memory_order_acquire);
    }

private:
    explicit StringInterner(bool isSingleton);

    struct SvHash
    {
        auto operator()(std::string_view sv) const noexcept -> size_t;
    };
    struct Shard
    {
        std::mutex m_Mu;
        std::unordered_map<std::string_view, SymbolId, SvHash, std::equal_to<>> m_Map;
    };

    static auto EmptyString() noexcept -> const std::string&;
    auto EnsurePage(uint32_t pageIdx) -> Page*;
    void SeedBuiltins();

    bool m_IsSingleton = false;
    std::unique_ptr<std::array<std::unique_ptr<Page>, k_MaxPages>> m_OwnedPages;
    std::unique_ptr<std::array<std::atomic<Page*>, k_MaxPages>> m_Pages;
    std::atomic<uint32_t> m_NextId{0};
    std::atomic<uint32_t> m_PublishedCount{0};
    std::mutex m_PageMu;
    std::array<Shard, k_ShardCount> m_Shards{};
};

// Four-byte handle into the process-wide table. Compiler APIs intentionally
// accept text as a handle and borrow the stored bytes as a string or view.
class InternedString
{
    SymbolId m_Id = k_EmptySymbolId;

    struct RawTag
    {
    };
    constexpr InternedString(RawTag, SymbolId id) noexcept : m_Id(id)
    {
    }

public:
    constexpr InternedString() noexcept = default;
    // NOLINTNEXTLINE(google-explicit-constructor)
    InternedString(std::string_view sv) : m_Id(StringInterner::Instance().Intern(sv))
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor)
    InternedString(const std::string& s) : m_Id(StringInterner::Instance().Intern(std::string_view(s)))
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor)
    InternedString(const char* s) : m_Id(s ? StringInterner::Instance().Intern(std::string_view(s)) : k_EmptySymbolId)
    {
    }

    static constexpr auto FromId(SymbolId id) noexcept -> InternedString
    {
        return InternedString(RawTag{}, id);
    }

    auto operator=(std::string_view sv) -> InternedString&
    {
        m_Id = StringInterner::Instance().Intern(sv);
        return *this;
    }
    auto operator=(const std::string& s) -> InternedString&
    {
        m_Id = StringInterner::Instance().Intern(std::string_view(s));
        return *this;
    }
    auto operator=(const char* s) -> InternedString&
    {
        m_Id = s ? StringInterner::Instance().Intern(std::string_view(s)) : k_EmptySymbolId;
        return *this;
    }

    [[nodiscard]]
    constexpr auto Id() const noexcept -> SymbolId
    {
        return m_Id;
    }
    [[nodiscard]]
    constexpr auto SymbolId() const noexcept -> SymbolId
    {
        return m_Id;
    }

    [[nodiscard]]
    auto Str() const noexcept -> const std::string&
    {
        return StringInterner::Instance().Str(m_Id);
    }
    // NOLINTNEXTLINE(google-explicit-constructor)
    operator const std::string&() const noexcept
    {
        return Str();
    }
    // NOLINTNEXTLINE(google-explicit-constructor)
    operator std::string_view() const noexcept
    {
        return Str();
    }

    [[nodiscard]]
    constexpr auto Empty() const noexcept -> bool
    {
        return m_Id == k_EmptySymbolId;
    }
    [[nodiscard]]
    auto Size() const noexcept -> size_t
    {
        return Str().size();
    }
    [[nodiscard]]
    auto CStr() const noexcept -> const char*
    {
        return Str().c_str();
    }
    [[nodiscard]]
    auto Data() const noexcept -> const char*
    {
        return Str().data();
    }

    constexpr void Clear() noexcept
    {
        m_Id = k_EmptySymbolId;
    }
    constexpr void Swap(InternedString& other) noexcept
    {
        std::swap(m_Id, other.m_Id);
    }

    auto operator[](size_t index) const noexcept -> char
    {
        return Str()[index];
    }
    [[nodiscard]]
    auto Front() const noexcept -> char
    {
        return Str().front();
    }
    [[nodiscard]]
    auto Back() const noexcept -> char
    {
        return Str().back();
    }
    [[nodiscard]]
    // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ range-for customization point.
    auto begin() const noexcept
    {
        return Str().begin();
    }
    [[nodiscard]]
    // NOLINTNEXTLINE(readability-identifier-naming) -- Standard C++ range-for customization point.
    auto end() const noexcept
    {
        return Str().end();
    }

    [[nodiscard]]
    auto StartsWith(std::string_view prefix) const noexcept -> bool
    {
        return std::string_view(Str()).starts_with(prefix);
    }
    [[nodiscard]]
    auto StartsWith(char ch) const noexcept -> bool
    {
        return std::string_view(Str()).starts_with(ch);
    }
    [[nodiscard]]
    auto EndsWith(std::string_view suffix) const noexcept -> bool
    {
        return std::string_view(Str()).ends_with(suffix);
    }
    [[nodiscard]]
    auto EndsWith(char ch) const noexcept -> bool
    {
        return std::string_view(Str()).ends_with(ch);
    }
    [[nodiscard]]
    auto Find(std::string_view needle, size_t pos = 0) const noexcept -> size_t
    {
        return Str().find(needle, pos);
    }
    [[nodiscard]]
    auto Find(char ch, size_t pos = 0) const noexcept -> size_t
    {
        return Str().find(ch, pos);
    }
    [[nodiscard]]
    auto Rfind(std::string_view needle, size_t pos = std::string::npos) const noexcept -> size_t
    {
        return Str().rfind(needle, pos);
    }
    [[nodiscard]]
    auto Rfind(char ch, size_t pos = std::string::npos) const noexcept -> size_t
    {
        return Str().rfind(ch, pos);
    }
    [[nodiscard]]
    auto Substr(size_t pos = 0, size_t count = std::string::npos) const -> std::string
    {
        return Str().substr(pos, count);
    }

    friend constexpr auto operator==(InternedString a, InternedString b) noexcept -> bool
    {
        return a.m_Id == b.m_Id;
    }
    friend auto operator==(InternedString a, std::string_view b) noexcept -> bool
    {
        return std::string_view(a.Str()) == b;
    }
    friend auto operator==(InternedString a, const std::string& b) noexcept -> bool
    {
        return a.Str() == b;
    }
    friend auto operator==(InternedString a, const char* b) noexcept -> bool
    {
        return b ? a.Str() == b : a.Empty();
    }

    friend auto operator<=>(InternedString a, InternedString b) noexcept -> std::strong_ordering
    {
        return a.m_Id == b.m_Id ? std::strong_ordering::equal : (a.Str() <=> b.Str());
    }
    friend auto operator<=>(InternedString a, std::string_view b) noexcept -> std::strong_ordering
    {
        return std::string_view(a.Str()) <=> b;
    }
    friend auto operator<=>(InternedString a, const std::string& b) noexcept -> std::strong_ordering
    {
        return a.Str() <=> b;
    }
    friend auto operator<=>(InternedString a, const char* b) noexcept -> std::strong_ordering
    {
        return std::string_view(a.Str()) <=> (b ? std::string_view(b) : std::string_view{});
    }

    friend auto operator+(InternedString a, InternedString b) -> std::string
    {
        return a.Str() + b.Str();
    }
    friend auto operator+(InternedString a, const std::string& b) -> std::string
    {
        return a.Str() + b;
    }
    friend auto operator+(const std::string& a, InternedString b) -> std::string
    {
        return a + b.Str();
    }
    friend auto operator+(InternedString a, std::string_view b) -> std::string
    {
        std::string out;
        out.reserve(a.Size() + b.size());
        out += a.Str();
        out += b;
        return out;
    }
    friend auto operator+(std::string_view a, InternedString b) -> std::string
    {
        std::string out;
        out.reserve(a.size() + b.Size());
        out += a;
        out += b.Str();
        return out;
    }
    friend auto operator+(InternedString a, const char* b) -> std::string
    {
        return a.Str() + (b ? b : "");
    }
    friend auto operator+(const char* a, InternedString b) -> std::string
    {
        return std::string(a ? a : "") + b.Str();
    }
    friend auto operator+(InternedString a, char b) -> std::string
    {
        return a.Str() + b;
    }
    friend auto operator+(char a, InternedString b) -> std::string
    {
        return a + b.Str();
    }

    friend auto operator<<(std::ostream& out, InternedString s) -> std::ostream&;
};

static_assert(sizeof(InternedString) == sizeof(SymbolId), "InternedString must remain 4 bytes");

} // namespace Agni

template <>
struct std::hash<Agni::InternedString>
{
    auto operator()(Agni::InternedString s) const noexcept -> size_t
    {
        return std::hash<Agni::SymbolId>{}(s.Id());
    }
};
