#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/StringHash.hpp"
#include "cache/snapshot/Format.hpp"
#include "language/LangItems.hpp"
#include "model/Traits.hpp"
#include "model/TypeName.hpp"
#include "model/WideConstant.hpp"
#include "source/Span.hpp"

namespace Agni::SnapshotInternal
{

inline constexpr size_t k_MaxVecItems = size_t{1} << 20u;

inline void AppendU32Le(std::string& out, uint32_t v)
{
    out.push_back(static_cast<char>(v & 0xFFu));
    out.push_back(static_cast<char>((v >> 8u) & 0xFFu));
    out.push_back(static_cast<char>((v >> 16u) & 0xFFu));
    out.push_back(static_cast<char>((v >> 24u) & 0xFFu));
}

inline void AppendU64Le(std::string& out, uint64_t v)
{
    for (unsigned i = 0; i < 8; ++i)
    {
        out.push_back(static_cast<char>((v >> (8u * i)) & 0xFFu));
    }
}

inline auto ReadU32LeRaw(const char* p) -> uint32_t
{
    return static_cast<uint32_t>(static_cast<unsigned char>(p[0])) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[1])) << 8u) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[2])) << 16u) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[3])) << 24u);
}

inline auto PackTraits(const TypeTraits& t) -> uint32_t
{
    uint32_t bits = static_cast<uint32_t>(t.m_Literal) << 20u;
    if (t.m_Copyable)
    {
        bits |= (1u << 0u);
    }
    if (t.m_Cleanup)
    {
        bits |= (1u << 1u);
    }
    if (t.m_Destructor)
    {
        bits |= (1u << 2u);
    }
    if (t.m_Enumeration)
    {
        bits |= (1u << 3u);
    }
    if (t.m_Results)
    {
        bits |= (1u << 4u);
    }
    if (t.m_Parametric)
    {
        bits |= (1u << 5u);
    }
    if (t.m_NeverDrops)
    {
        bits |= (1u << 6u);
    }
    if (t.m_InteriorRoot)
    {
        bits |= (1u << 7u);
    }
    if (t.m_Interior)
    {
        bits |= (1u << 8u);
    }
    if (t.m_Borrows)
    {
        bits |= (1u << 9u);
    }
    if (t.m_MutableBorrows)
    {
        bits |= (1u << 10u);
    }
    if (t.m_LoanDrop)
    {
        bits |= (1u << 11u);
    }
    if (t.m_LinearRoot)
    {
        bits |= (1u << 12u);
    }
    if (t.m_Linear)
    {
        bits |= (1u << 13u);
    }
    if (t.m_ReleasedLinear)
    {
        bits |= (1u << 14u);
    }
    if (t.m_Share)
    {
        bits |= (1u << 15u);
    }
    if (t.m_Transfer)
    {
        bits |= (1u << 16u);
    }
    if (t.m_ReloadSafe)
    {
        bits |= (1u << 17u);
    }
    if (t.m_Plain)
    {
        bits |= (1u << 18u);
    }
    if (t.m_ZeroValid)
    {
        bits |= (1u << 19u);
    }
    return bits;
}

inline auto UnpackTraits(uint32_t bits) -> TypeTraits
{
    TypeTraits t;
    t.m_Literal = static_cast<LiteralRole>(bits >> 20u);
    t.m_Copyable = (bits & (1u << 0u)) != 0;
    t.m_Cleanup = (bits & (1u << 1u)) != 0;
    t.m_Destructor = (bits & (1u << 2u)) != 0;
    t.m_Enumeration = (bits & (1u << 3u)) != 0;
    t.m_Results = (bits & (1u << 4u)) != 0;
    t.m_Parametric = (bits & (1u << 5u)) != 0;
    t.m_NeverDrops = (bits & (1u << 6u)) != 0;
    t.m_InteriorRoot = (bits & (1u << 7u)) != 0;
    t.m_Interior = (bits & (1u << 8u)) != 0;
    t.m_Borrows = (bits & (1u << 9u)) != 0;
    t.m_MutableBorrows = (bits & (1u << 10u)) != 0;
    t.m_LoanDrop = (bits & (1u << 11u)) != 0;
    t.m_LinearRoot = (bits & (1u << 12u)) != 0;
    t.m_Linear = (bits & (1u << 13u)) != 0;
    t.m_ReleasedLinear = (bits & (1u << 14u)) != 0;
    t.m_Share = (bits & (1u << 15u)) != 0;
    t.m_Transfer = (bits & (1u << 16u)) != 0;
    t.m_ReloadSafe = (bits & (1u << 17u)) != 0;
    t.m_Plain = (bits & (1u << 18u)) != 0;
    t.m_ZeroValid = (bits & (1u << 19u)) != 0;
    return t;
}

// ============================================================================
// Bounded Binary Writer & Reader (with local interned string table)
// ============================================================================

class BinWriter
{
public:
    std::string m_Buf;
    std::vector<std::string> m_Strings;
    StringUnorderedMap<uint32_t> m_StrIndex;
    bool m_Failed = false;
    bool m_SkipSpans = false;
    bool m_NormalizeLocals = false;
    std::unordered_map<int64_t, uint32_t> m_LocalSymMap;

    auto Intern(std::string_view s) -> uint32_t
    {
        if (const auto k_It = m_StrIndex.find(s); k_It != m_StrIndex.end())
        {
            return k_It->second;
        }
        const auto k_Id = static_cast<uint32_t>(m_Strings.size());
        m_Strings.emplace_back(s);
        m_StrIndex.emplace(m_Strings.back(), k_Id);
        return k_Id;
    }

    void WriteU8(uint8_t v)
    {
        m_Buf.push_back(static_cast<char>(v));
    }
    void WriteBool(bool v)
    {
        WriteU8(v ? 1u : 0u);
    }
    void WriteU16(uint16_t v)
    {
        WriteU8(static_cast<uint8_t>(static_cast<uint32_t>(v) & 0xFFu));
        WriteU8(static_cast<uint8_t>((static_cast<uint32_t>(v) >> 8u) & 0xFFu));
    }
    void WriteU32(uint32_t v)
    {
        AppendU32Le(m_Buf, v);
    }
    void WriteU64(uint64_t v)
    {
        AppendU64Le(m_Buf, v);
    }
    void WriteI64(int64_t v)
    {
        WriteU64(static_cast<uint64_t>(v));
    }
    void WriteVarUint(uint64_t v)
    {
        while (v >= 0x80u)
        {
            WriteU8(static_cast<uint8_t>((v & 0x7Fu) | 0x80u));
            v >>= 7u;
        }
        WriteU8(static_cast<uint8_t>(v));
    }
    void WriteVarInt(int64_t v)
    {
        const uint64_t k_Uv = static_cast<uint64_t>(v);
        const uint64_t k_Zz = (k_Uv << 1u) ^ (uint64_t{0} - (k_Uv >> 63u));
        WriteVarUint(k_Zz);
    }
    void WriteF64(double v)
    {
        uint64_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        WriteU64(bits);
    }
    void Bytes(const void* data, size_t n)
    {
        if (n > 0)
        {
            m_Buf.append(static_cast<const char*>(data), n);
        }
    }
    void WriteRawString(std::string_view s)
    {
        WriteVarUint(s.size());
        Bytes(s.data(), s.size());
    }
    void WriteString(std::string_view s)
    {
        WriteVarUint(Intern(s));
    }
    void WriteSpan(const Span& s)
    {
        if (m_SkipSpans)
        {
            return;
        }
        WriteVarUint(s.m_Start);
        WriteVarUint(s.m_End);
    }
    void LocalSym(int64_t s)
    {
        if (!m_NormalizeLocals || s < 0)
        {
            WriteVarInt(s);
            return;
        }
        auto [it, inserted] = m_LocalSymMap.try_emplace(s, static_cast<uint32_t>(m_LocalSymMap.size()));
        WriteVarUint(it->second);
    }
    void WriteWide(const Wide& w)
    {
        if (w >= static_cast<Wide>(INT64_MIN) && w <= static_cast<Wide>(INT64_MAX))
        {
            WriteU8(0);
            WriteVarInt(static_cast<int64_t>(w));
        }
        else
        {
            WriteU8(1);
            using UWide = unsigned _BitInt(256);
            const UWide k_Uw = static_cast<UWide>(w);
            for (unsigned k = 0; k < 4; ++k)
            {
                WriteU64(static_cast<uint64_t>(k_Uw >> (k * 64u)));
            }
        }
    }
    void WriteWideConst(const WideConstant& c)
    {
        if (!c)
        {
            WriteU8(0);
        }
        else
        {
            WriteU8(1);
            WriteWide(*c);
        }
    }

    // Finalizes into `[string_table][body]`.
    [[nodiscard]]
    auto FinishWithStrings() const -> std::string
    {
        BinWriter hdr;
        hdr.WriteVarUint(m_Strings.size());
        for (const auto& s : m_Strings)
        {
            hdr.WriteVarUint(s.size());
            hdr.Bytes(s.data(), s.size());
        }
        std::string out;
        out.reserve(hdr.m_Buf.size() + m_Buf.size());
        out.append(hdr.m_Buf);
        out.append(m_Buf);
        return out;
    }
};

class BinReader
{
public:
    const char* m_Ptr = nullptr;
    const char* m_End = nullptr;
    bool m_Failed = false;
    size_t m_Depth = 0;
    std::vector<std::string> m_Strings;
    std::vector<std::optional<TypeName>> m_TypeNames;
    std::unordered_map<uint32_t, std::shared_ptr<TypeTraits>> m_SharedTraits;

    BinReader(const char* data, size_t size) : m_Ptr(data), m_End(data + size)
    {
    }

    [[nodiscard]]
    auto Remaining() const noexcept -> size_t
    {
        return static_cast<size_t>(m_End - m_Ptr);
    }
    void Fail() noexcept
    {
        m_Failed = true;
    }
    auto EnterDepth() noexcept -> bool
    {
        if (m_Failed || m_Depth >= k_StdSnapshotMaxDepth)
        {
            m_Failed = true;
            return false;
        }
        ++m_Depth;
        return true;
    }
    void LeaveDepth() noexcept
    {
        if (m_Depth > 0)
        {
            --m_Depth;
        }
    }

    auto ReadU8() noexcept -> uint8_t
    {
        if (m_Failed || Remaining() < 1)
        {
            m_Failed = true;
            return 0;
        }
        return static_cast<uint8_t>(*m_Ptr++);
    }
    auto ReadBool() noexcept -> bool
    {
        const uint8_t k_V = ReadU8();
        if (k_V > 1)
        {
            m_Failed = true;
            return false;
        }
        return k_V == 1;
    }
    auto ReadU16() noexcept -> uint16_t
    {
        if (m_Failed || Remaining() < 2)
        {
            m_Failed = true;
            return 0;
        }
        const uint16_t k_V = static_cast<uint16_t>(static_cast<uint32_t>(static_cast<uint8_t>(m_Ptr[0])) |
                                                   (static_cast<uint32_t>(static_cast<uint8_t>(m_Ptr[1])) << 8u));
        m_Ptr += 2;
        return k_V;
    }
    auto ReadU32() noexcept -> uint32_t
    {
        if (m_Failed || Remaining() < 4)
        {
            m_Failed = true;
            return 0;
        }
        const uint32_t k_V = static_cast<uint32_t>(static_cast<uint8_t>(m_Ptr[0])) |
                             (static_cast<uint32_t>(static_cast<uint8_t>(m_Ptr[1])) << 8u) |
                             (static_cast<uint32_t>(static_cast<uint8_t>(m_Ptr[2])) << 16u) |
                             (static_cast<uint32_t>(static_cast<uint8_t>(m_Ptr[3])) << 24u);
        m_Ptr += 4;
        return k_V;
    }
    auto ReadU64() noexcept -> uint64_t
    {
        if (m_Failed || Remaining() < 8)
        {
            m_Failed = true;
            return 0;
        }
        uint64_t v = 0;
        for (unsigned i = 0; i < 8; ++i)
        {
            v |= static_cast<uint64_t>(static_cast<uint8_t>(m_Ptr[i])) << (8u * i);
        }
        m_Ptr += 8;
        return v;
    }
    auto ReadI64() noexcept -> int64_t
    {
        return static_cast<int64_t>(ReadU64());
    }
    auto ReadVarUint() noexcept -> uint64_t
    {
        uint64_t result = 0;
        unsigned shift = 0;
        while (true)
        {
            if (m_Failed || Remaining() < 1 || shift >= 64)
            {
                m_Failed = true;
                return 0;
            }
            const uint8_t k_Byte = static_cast<uint8_t>(*m_Ptr++);
            if (shift == 63 && k_Byte > 1)
            {
                m_Failed = true;
                return 0;
            }
            result |= static_cast<uint64_t>(k_Byte & 0x7Fu) << shift;
            if ((k_Byte & 0x80u) == 0)
            {
                return result;
            }
            shift += 7;
        }
    }
    auto ReadVarInt() noexcept -> int64_t
    {
        const uint64_t k_Zz = ReadVarUint();
        return static_cast<int64_t>((k_Zz >> 1u) ^ (~(k_Zz & 1u) + 1u));
    }
    auto ReadF64() noexcept -> double
    {
        const uint64_t k_Bits = ReadU64();
        double v = 0.0;
        std::memcpy(&v, &k_Bits, sizeof(v));
        return v;
    }
    auto ReadBytes(void* dst, size_t n) noexcept -> bool
    {
        if (m_Failed || Remaining() < n)
        {
            m_Failed = true;
            return false;
        }
        if (n > 0)
        {
            std::memcpy(dst, m_Ptr, n);
            m_Ptr += n;
        }
        return true;
    }
    auto Count(size_t maxItems, size_t minBytesPerItem = 1) noexcept -> size_t
    {
        const uint64_t k_N = ReadVarUint();
        if (m_Failed || k_N > maxItems || (minBytesPerItem > 0 && k_N > Remaining() / minBytesPerItem))
        {
            m_Failed = true;
            return 0;
        }
        return static_cast<size_t>(k_N);
    }
    auto ReadRawString() -> std::string
    {
        const size_t k_N = Count(k_StdSnapshotMaxBytes, 1);
        if (m_Failed)
        {
            return {};
        }
        std::string s(m_Ptr, k_N);
        m_Ptr += k_N;
        return s;
    }
    auto ReadStringTable() -> bool
    {
        const size_t k_N = Count(k_StdSnapshotMaxStrings, 1);
        if (m_Failed)
        {
            return false;
        }
        m_Strings.resize(k_N);
        m_TypeNames.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            m_Strings[i] = ReadRawString();
            if (m_Failed)
            {
                return false;
            }
        }
        return true;
    }
    auto ReadStringRef() -> const std::string&
    {
        static const std::string k_Empty;
        const uint64_t k_Id = ReadVarUint();
        if (m_Failed || k_Id >= m_Strings.size())
        {
            m_Failed = true;
            return k_Empty;
        }
        return m_Strings[static_cast<size_t>(k_Id)];
    }
    auto ReadString() -> std::string
    {
        return ReadStringRef();
    }
    auto ReadTypeName() -> TypeName
    {
        const uint64_t k_Id = ReadVarUint();
        if (m_Failed || k_Id >= m_Strings.size())
        {
            m_Failed = true;
            return {};
        }
        const auto k_Idx = static_cast<size_t>(k_Id);
        auto& slot = m_TypeNames[k_Idx];
        if (!slot.has_value())
        {
            return slot.emplace(m_Strings[k_Idx]);
        }
        return *slot;
    }
    auto InternTraits(uint32_t bits) -> std::shared_ptr<TypeTraits>
    {
        auto [it, fresh] = m_SharedTraits.try_emplace(bits);
        if (fresh)
        {
            it->second = std::make_shared<TypeTraits>(UnpackTraits(bits));
        }
        return it->second;
    }
    auto ReadSpan() noexcept -> Span
    {
        Span s;
        s.m_Start = static_cast<size_t>(ReadVarUint());
        s.m_End = static_cast<size_t>(ReadVarUint());
        return s;
    }
    auto ReadWide() noexcept -> Wide
    {
        const uint8_t k_Tag = ReadU8();
        if (m_Failed)
        {
            return 0;
        }
        if (k_Tag == 0)
        {
            return static_cast<Wide>(ReadVarInt());
        }
        if (k_Tag == 1)
        {
            using UWide = unsigned _BitInt(256);
            UWide uw = 0;
            for (unsigned k = 0; k < 4; ++k)
            {
                const uint64_t k_Limb = ReadU64();
                uw |= static_cast<UWide>(k_Limb) << (k * 64u);
            }
            return static_cast<Wide>(uw);
        }
        m_Failed = true;
        return 0;
    }
    auto ReadWideConst() -> WideConstant
    {
        const uint8_t k_Tag = ReadU8();
        if (m_Failed)
        {
            return {};
        }
        if (k_Tag == 0)
        {
            return {};
        }
        if (k_Tag == 1)
        {
            return WideConstant(ReadWide());
        }
        m_Failed = true;
        return {};
    }
};

} // namespace Agni::SnapshotInternal
