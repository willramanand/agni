#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>

#include "base/Interner.hpp"

namespace Agni
{

// Hybrid 8-byte immutable spelling of a type.
// - Bit 0 == 1: interned SymbolId ((id << 1) | 1) in StringInterner for names
// <= 512 bytes
//   (zero heap allocation, zero atomic refcount, O(1) equality).
// - Bit 0 == 0: intrusive refcounted heap LongTypeName* for huge names > 512
// bytes (e.g. from
//   doubling aliases) so long temporary/alias spellings never accumulate in the
//   global interner and are freed deterministically when Types / memos drop.
class TypeName
{
    struct LongTypeName
    {
        std::atomic<uint32_t> m_Refs{1};
        std::string m_Text;
    };
    static_assert(alignof(LongTypeName) >= 8, "LongTypeName alignment must leave TypeName tag bit 0 clear");

    static constexpr size_t k_MaxInternedBytes = 512;
    static constexpr uintptr_t k_InternedTag = uintptr_t{1};
    static constexpr uintptr_t k_EmptyBits = (static_cast<uintptr_t>(k_EmptySymbolId) << 1u) | k_InternedTag;

    uintptr_t m_Bits = k_EmptyBits;

    struct RawTag
    {
    };
    TypeName(RawTag, uintptr_t bits) noexcept : m_Bits(bits)
    {
    }

    [[nodiscard]]
    auto LongPtr() const noexcept -> LongTypeName*
    {
        // Only the untagged representation contains a LongTypeName pointer.
        // NOLINTNEXTLINE(performance-no-int-to-ptr,cppcoreguidelines-pro-type-reinterpret-cast) -- Tagged ptr.
        return reinterpret_cast<LongTypeName*>(m_Bits);
    }

    static auto MakeBits(std::string_view value) -> uintptr_t
    {
        if (value.empty())
        {
            return k_EmptyBits;
        }
        if (value.size() <= k_MaxInternedBytes)
        {
            return (static_cast<uintptr_t>(StringInterner::Instance().Intern(value)) << 1u) | k_InternedTag;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) -- Refcounted payload owned by m_Bits.
        const auto* p = new LongTypeName{1, std::string(value)};
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- Alignment tag bit check.
        assert((reinterpret_cast<uintptr_t>(p) & k_InternedTag) == 0);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- Store untagged LongTypeName ptr.
        return reinterpret_cast<uintptr_t>(p);
    }

    void Release() noexcept
    {
        if (!IsInterned())
        {
            LongTypeName* p = LongPtr();
            if (p && p->m_Refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
            {
                // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) -- Final refcount frees LongTypeName.
                delete p;
            }
        }
    }

public:
    TypeName() noexcept = default;
    // NOLINTNEXTLINE(google-explicit-constructor) -- Intentional implicit value handle conversion.
    TypeName(std::string_view value) : m_Bits(MakeBits(value))
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Intentional implicit value handle conversion.
    TypeName(const std::string& value) : m_Bits(MakeBits(std::string_view(value)))
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Intentional implicit value handle conversion.
    TypeName(const char* value) : m_Bits(value ? MakeBits(std::string_view(value)) : k_EmptyBits)
    {
    }
    TypeName(const TypeName& other) noexcept : m_Bits(other.m_Bits)
    {
        if (!IsInterned())
        {
            LongPtr()->m_Refs.fetch_add(1, std::memory_order_relaxed);
        }
    }
    TypeName(TypeName&& other) noexcept : m_Bits(other.m_Bits)
    {
        other.m_Bits = k_EmptyBits;
    }
    auto operator=(const TypeName& other) noexcept -> TypeName&
    {
        if (this != &other)
        {
            if (!other.IsInterned())
            {
                other.LongPtr()->m_Refs.fetch_add(1, std::memory_order_relaxed);
            }
            Release();
            m_Bits = other.m_Bits;
        }
        return *this;
    }
    auto operator=(TypeName&& other) noexcept -> TypeName&
    {
        if (this != &other)
        {
            Release();
            m_Bits = other.m_Bits;
            other.m_Bits = k_EmptyBits;
        }
        return *this;
    }
    ~TypeName()
    {
        Release();
    }

    static auto FromSymbolId(SymbolId id) noexcept -> TypeName
    {
        return TypeName(RawTag{}, (static_cast<uintptr_t>(id) << 1u) | k_InternedTag);
    }
    static auto VoidName() noexcept -> const TypeName&
    {
        static const TypeName k_V = FromSymbolId(k_VoidSymbolId);
        return k_V;
    }
    [[nodiscard]]
    constexpr auto IsInterned() const noexcept -> bool
    {
        return (m_Bits & k_InternedTag) != 0;
    }
    [[nodiscard]]
    constexpr auto SymbolId() const noexcept -> std::optional<Agni::SymbolId>
    {
        return IsInterned() ? std::optional<Agni::SymbolId>(static_cast<Agni::SymbolId>(m_Bits >> 1u)) : std::nullopt;
    }
    // Disjoint 64-bit identity key for caches/memos: odd for interned SymbolId,
    // even aligned pointer for LongTypeName* (callers must keep TypeName alive in
    // the memo to prevent ABA).
    [[nodiscard]]
    auto MemoKey() const noexcept -> uint64_t
    {
        return static_cast<uint64_t>(m_Bits);
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Intentional implicit string borrow conversion.
    operator const std::string&() const noexcept
    {
        return Str();
    }
    [[nodiscard]]
    auto Str() const noexcept -> const std::string&
    {
        if (IsInterned())
        {
            return StringInterner::Instance().Str(static_cast<::Agni::SymbolId>(m_Bits >> 1u));
        }
        return LongPtr()->m_Text;
    }
    // Same interned id or shared LongTypeName allocation: O(1) without comparing
    // text.
    [[nodiscard]]
    constexpr auto Shares(const TypeName& other) const noexcept -> bool
    {
        return m_Bits == other.m_Bits;
    }
    [[nodiscard]]
    auto Identity() const noexcept -> const std::string*
    {
        return &Str();
    }
    void Swap(TypeName& other) noexcept
    {
        std::swap(m_Bits, other.m_Bits);
    }
    [[nodiscard]]
    auto Size() const noexcept -> size_t
    {
        return Str().size();
    }
    [[nodiscard]]
    constexpr auto Empty() const noexcept -> bool
    {
        return m_Bits == k_EmptyBits;
    }
    auto operator[](size_t index) const noexcept -> char
    {
        return Str()[index];
    }
    [[nodiscard]]
    auto CStr() const noexcept -> const char*
    {
        return Str().c_str();
    }
    [[nodiscard]]
    auto StartsWith(std::string_view prefix) const noexcept -> bool
    {
        return Str().starts_with(prefix);
    }
    [[nodiscard]]
    auto StartsWith(char prefix) const noexcept -> bool
    {
        return Str().starts_with(prefix);
    }
    [[nodiscard]]
    auto EndsWith(std::string_view suffix) const noexcept -> bool
    {
        return Str().ends_with(suffix);
    }
    [[nodiscard]]
    auto EndsWith(char suffix) const noexcept -> bool
    {
        return Str().ends_with(suffix);
    }
    [[nodiscard]]
    auto Find(std::string_view needle, size_t from = 0) const noexcept -> size_t
    {
        return Str().find(needle, from);
    }
    [[nodiscard]]
    auto Find(char needle, size_t from = 0) const noexcept -> size_t
    {
        return Str().find(needle, from);
    }
    [[nodiscard]]
    auto Rfind(char needle, size_t from = std::string::npos) const noexcept -> size_t
    {
        return Str().rfind(needle, from);
    }
    [[nodiscard]]
    auto Substr(size_t from, size_t count = std::string::npos) const -> std::string
    {
        return Str().substr(from, count);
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
    friend auto operator==(const TypeName& a, const TypeName& b) noexcept -> bool
    {
        if (a.m_Bits == b.m_Bits)
        {
            return true;
        }
        if (a.IsInterned() != b.IsInterned() || a.IsInterned())
        {
            return false;
        }
        return a.LongPtr()->m_Text == b.LongPtr()->m_Text;
    }
    friend auto operator==(const TypeName& a, InternedString b) noexcept -> bool
    {
        if (a.IsInterned())
        {
            return static_cast<::Agni::SymbolId>(a.m_Bits >> 1u) == b.Id();
        }
        return a.LongPtr()->m_Text == b.Str();
    }
    friend auto operator==(const TypeName& a, std::string_view b) noexcept -> bool
    {
        return std::string_view(a.Str()) == b;
    }
    friend auto operator==(const TypeName& a, const char* b) noexcept -> bool
    {
        return b ? a.Str() == b : a.Empty();
    }
    friend auto operator==(const TypeName& a, const std::string& b) noexcept -> bool
    {
        return a.Str() == b;
    }
    friend auto operator<=>(const TypeName& a, const TypeName& b) noexcept
    {
        return a.m_Bits == b.m_Bits ? std::strong_ordering::equal
                                    : (std::string_view(a.Str()) <=> std::string_view(b.Str()));
    }
    friend auto operator<=>(const TypeName& a, const std::string& b) noexcept
    {
        return std::string_view(a.Str()) <=> std::string_view(b);
    }
    friend auto operator<=>(const TypeName& a, std::string_view b) noexcept
    {
        return std::string_view(a.Str()) <=> b;
    }
    friend auto operator<=>(const TypeName& a, const char* b) noexcept
    {
        return std::string_view(a.Str()) <=> (b ? std::string_view(b) : std::string_view{});
    }
    friend auto operator+(const TypeName& a, const std::string& b) -> std::string
    {
        return a.Str() + b;
    }
    friend auto operator+(const std::string& a, const TypeName& b) -> std::string
    {
        return a + b.Str();
    }
    friend auto operator+(const TypeName& a, const char* b) -> std::string
    {
        return a.Str() + (b ? b : "");
    }
    friend auto operator+(const char* a, const TypeName& b) -> std::string
    {
        return std::string(a ? a : "") + b.Str();
    }
    friend auto operator+(const TypeName& a, char b) -> std::string
    {
        return a.Str() + b;
    }
    friend auto operator+(char a, const TypeName& b) -> std::string
    {
        return a + b.Str();
    }
    friend auto operator+(const TypeName& a, const TypeName& b) -> std::string
    {
        return a.Str() + b.Str();
    }
    friend auto operator<<(std::ostream& out, const TypeName& name) -> std::ostream&
    {
        return out << name.Str();
    }
};
static_assert(sizeof(TypeName) == sizeof(uintptr_t), "TypeName must remain 8 bytes");
// 4-byte interned string replacing cold heap strings in Type and Stmt while
// remaining drop-in compatible with read/assign/compare operations.
using CompactString = InternedString;

} // namespace Agni
