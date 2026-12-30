#pragma once

#include <array>
#include <cmath>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>

namespace Agni
{

struct Type;

namespace Detail
{
template <bool Signed>
class PortableWide
{
    std::array<uint64_t, 4> m_Words{0, 0, 0, 0};

    template <bool OtherSigned>
    friend class PortableWide;

    static constexpr void Mul64(uint64_t a, uint64_t b, uint64_t& lo, uint64_t& hi) noexcept
    {
        const uint64_t k_Al = a & 0xFFFFFFFFULL;
        const uint64_t k_Ah = a >> 32U;
        const uint64_t k_Bl = b & 0xFFFFFFFFULL;
        const uint64_t k_Bh = b >> 32U;
        const uint64_t k_P0 = k_Al * k_Bl;
        const uint64_t k_P1 = k_Al * k_Bh;
        const uint64_t k_P2 = k_Ah * k_Bl;
        const uint64_t k_P3 = k_Ah * k_Bh;
        const uint64_t k_Mid = (k_P0 >> 32U) + (k_P1 & 0xFFFFFFFFULL) + (k_P2 & 0xFFFFFFFFULL);
        lo = (k_P0 & 0xFFFFFFFFULL) | (k_Mid << 32U);
        hi = k_P3 + (k_P1 >> 32U) + (k_P2 >> 32U) + (k_Mid >> 32U);
    }

    static constexpr auto AddWords(const std::array<uint64_t, 4>& a, const std::array<uint64_t, 4>& b) noexcept
        -> std::array<uint64_t, 4>
    {
        std::array<uint64_t, 4> out{};
        uint64_t carry = 0;
        for (size_t i = 0; i < 4; ++i)
        {
            const uint64_t k_S1 = a[i] + b[i];
            const uint64_t k_C1 = k_S1 < a[i] ? 1ULL : 0ULL;
            const uint64_t k_S2 = k_S1 + carry;
            const uint64_t k_C2 = k_S2 < k_S1 ? 1ULL : 0ULL;
            out[i] = k_S2;
            carry = k_C1 + k_C2;
        }
        return out;
    }

    static constexpr auto SubWords(const std::array<uint64_t, 4>& a, const std::array<uint64_t, 4>& b) noexcept
        -> std::array<uint64_t, 4>
    {
        std::array<uint64_t, 4> out{};
        uint64_t borrow = 0;
        for (size_t i = 0; i < 4; ++i)
        {
            const uint64_t k_D1 = a[i] - b[i];
            const uint64_t k_B1 = a[i] < b[i] ? 1ULL : 0ULL;
            const uint64_t k_D2 = k_D1 - borrow;
            const uint64_t k_B2 = k_D1 < borrow ? 1ULL : 0ULL;
            out[i] = k_D2;
            borrow = k_B1 + k_B2;
        }
        return out;
    }

    static constexpr auto NegWords(const std::array<uint64_t, 4>& a) noexcept -> std::array<uint64_t, 4>
    {
        return SubWords({0, 0, 0, 0}, a);
    }

    static constexpr auto CmpUnsigned(const std::array<uint64_t, 4>& a, const std::array<uint64_t, 4>& b) noexcept
        -> std::strong_ordering
    {
        for (size_t rev = 4; rev > 0; --rev)
        {
            const size_t k_Idx = rev - 1;
            if (a[k_Idx] != b[k_Idx])
            {
                return a[k_Idx] < b[k_Idx] ? std::strong_ordering::less : std::strong_ordering::greater;
            }
        }
        return std::strong_ordering::equal;
    }

    static constexpr auto ShlWords(const std::array<uint64_t, 4>& a, unsigned shift) noexcept -> std::array<uint64_t, 4>
    {
        if (shift >= 256U)
        {
            return {0, 0, 0, 0};
        }
        std::array<uint64_t, 4> out{0, 0, 0, 0};
        const unsigned k_WordShift = shift / 64U;
        const unsigned k_BitShift = shift % 64U;
        for (unsigned i = 0; i < 4U; ++i)
        {
            if (i >= k_WordShift)
            {
                const unsigned k_Src = i - k_WordShift;
                out[i] = a[k_Src] << k_BitShift;
                if (k_BitShift != 0U && k_Src > 0U)
                {
                    out[i] |= a[k_Src - 1U] >> (64U - k_BitShift);
                }
            }
        }
        return out;
    }

    static constexpr auto ShrWords(const std::array<uint64_t, 4>& a, unsigned shift, bool arithmetic) noexcept
        -> std::array<uint64_t, 4>
    {
        const uint64_t k_Fill = (arithmetic && (a[3] & (uint64_t{1} << 63U)) != 0ULL) ? ~uint64_t{0} : uint64_t{0};
        if (shift >= 256U)
        {
            return {k_Fill, k_Fill, k_Fill, k_Fill};
        }
        std::array<uint64_t, 4> out{k_Fill, k_Fill, k_Fill, k_Fill};
        const unsigned k_WordShift = shift / 64U;
        const unsigned k_BitShift = shift % 64U;
        for (unsigned i = 0; i < 4U; ++i)
        {
            const unsigned k_Src = i + k_WordShift;
            if (k_Src < 4U)
            {
                out[i] = a[k_Src] >> k_BitShift;
                if (k_BitShift != 0U)
                {
                    const uint64_t k_High = (k_Src + 1U < 4U) ? a[k_Src + 1U] : k_Fill;
                    out[i] |= k_High << (64U - k_BitShift);
                }
            }
        }
        return out;
    }

    static constexpr auto MulWords(const std::array<uint64_t, 4>& a, const std::array<uint64_t, 4>& b) noexcept
        -> std::array<uint64_t, 4>
    {
        std::array<uint64_t, 4> out{0, 0, 0, 0};
        for (size_t i = 0; i < 4; ++i)
        {
            uint64_t carry = 0;
            for (size_t j = 0; i + j < 4; ++j)
            {
                uint64_t lo = 0;
                uint64_t hi = 0;
                Mul64(a[i], b[j], lo, hi);
                const uint64_t k_S1 = out[i + j] + lo;
                const uint64_t k_C1 = k_S1 < out[i + j] ? 1ULL : 0ULL;
                const uint64_t k_S2 = k_S1 + carry;
                const uint64_t k_C2 = k_S2 < k_S1 ? 1ULL : 0ULL;
                out[i + j] = k_S2;
                carry = hi + k_C1 + k_C2;
            }
        }
        return out;
    }

    static constexpr auto DivModUnsigned(const std::array<uint64_t, 4>& num,
                                         const std::array<uint64_t, 4>& den) noexcept
        -> std::pair<std::array<uint64_t, 4>, std::array<uint64_t, 4>>
    {
        if ((den[0] | den[1] | den[2] | den[3]) == 0ULL)
        {
            return {{0, 0, 0, 0}, {0, 0, 0, 0}};
        }
        std::array<uint64_t, 4> q{0, 0, 0, 0};
        std::array<uint64_t, 4> r{0, 0, 0, 0};
        for (unsigned bit = 256U; bit > 0U; --bit)
        {
            const unsigned k_Pos = bit - 1U;
            r = ShlWords(r, 1U);
            r[0] |= (num[k_Pos / 64U] >> (k_Pos % 64U)) & 1ULL;
            if (CmpUnsigned(r, den) != std::strong_ordering::less)
            {
                r = SubWords(r, den);
                q[k_Pos / 64U] |= uint64_t{1} << (k_Pos % 64U);
            }
        }
        return {q, r};
    }

    [[nodiscard]]
    constexpr auto IsNegative() const noexcept -> bool
    {
        return Signed && (m_Words[3] & (uint64_t{1} << 63U)) != 0ULL;
    }

    static constexpr auto FromWords(const std::array<uint64_t, 4>& words) noexcept -> PortableWide
    {
        PortableWide out;
        out.m_Words = words;
        return out;
    }

public:
    constexpr PortableWide() noexcept = default;

    template <std::integral T>
    // NOLINTNEXTLINE(google-explicit-constructor) -- Integral promotion parity with _BitInt(256).
    constexpr PortableWide(T value) noexcept
    {
        if constexpr (std::is_signed_v<T>)
        {
            const int64_t k_S = static_cast<int64_t>(value);
            m_Words[0] = static_cast<uint64_t>(k_S);
            const uint64_t k_Ext = k_S < 0 ? ~uint64_t{0} : uint64_t{0};
            m_Words[1] = k_Ext;
            m_Words[2] = k_Ext;
            m_Words[3] = k_Ext;
        }
        else
        {
            m_Words[0] = static_cast<uint64_t>(value);
        }
    }

#ifdef __SIZEOF_INT128__
    // NOLINTNEXTLINE(google-explicit-constructor) -- Integral promotion parity with _BitInt(256).
    constexpr PortableWide(__int128 value) noexcept
    {
        const unsigned __int128 k_U = static_cast<unsigned __int128>(value);
        m_Words[0] = static_cast<uint64_t>(k_U);
        m_Words[1] = static_cast<uint64_t>(k_U >> 64U);
        const uint64_t k_Ext = value < 0 ? ~uint64_t{0} : uint64_t{0};
        m_Words[2] = k_Ext;
        m_Words[3] = k_Ext;
    }

    // NOLINTNEXTLINE(google-explicit-constructor) -- Integral promotion parity with _BitInt(256).
    constexpr PortableWide(unsigned __int128 value) noexcept
    {
        m_Words[0] = static_cast<uint64_t>(value);
        m_Words[1] = static_cast<uint64_t>(value >> 64U);
    }

    explicit constexpr operator unsigned __int128() const noexcept
    {
        return (static_cast<unsigned __int128>(m_Words[1]) << 64U) | static_cast<unsigned __int128>(m_Words[0]);
    }

    explicit constexpr operator __int128() const noexcept
    {
        return static_cast<__int128>(static_cast<unsigned __int128>(*this));
    }
#endif

    explicit constexpr PortableWide(const PortableWide<!Signed>& other) noexcept : m_Words(other.m_Words)
    {
    }

    explicit PortableWide(double value) noexcept
    {
        if (!std::isfinite(value))
        {
            return;
        }
        const bool k_Neg = value < 0.0;
        const double k_Mag = std::trunc(std::abs(value));
        if (k_Mag == 0.0)
        {
            return;
        }
        int exp = 0;
        const double k_Frac = std::frexp(k_Mag, &exp);
        if (exp <= 0)
        {
            return;
        }
        const uint64_t k_Mant = static_cast<uint64_t>(std::ldexp(k_Frac, 53));
        std::array<uint64_t, 4> words{k_Mant, 0, 0, 0};
        if (exp >= 53)
        {
            words = ShlWords(words, static_cast<unsigned>(exp - 53));
        }
        else
        {
            words = ShrWords(words, static_cast<unsigned>(53 - exp), false);
        }
        m_Words = k_Neg ? NegWords(words) : words;
    }

    explicit constexpr operator bool() const noexcept
    {
        return (m_Words[0] | m_Words[1] | m_Words[2] | m_Words[3]) != 0ULL;
    }

    template <std::integral T>
        requires(!std::same_as<T, bool>)
    explicit constexpr operator T() const noexcept
    {
        return static_cast<T>(m_Words[0]);
    }

    explicit operator double() const noexcept
    {
        const bool k_Neg = IsNegative();
        std::array<uint64_t, 4> mag = k_Neg ? NegWords(m_Words) : m_Words;
        int shift = 0;
        while ((mag[1] | mag[2] | mag[3]) != 0ULL || (mag[0] >> 53U) != 0ULL)
        {
            const uint64_t k_Sticky = mag[0] & 1ULL;
            mag = ShrWords(mag, 1U, false);
            mag[0] |= k_Sticky;
            ++shift;
        }
        const double k_Out = std::ldexp(static_cast<double>(mag[0]), shift);
        return k_Neg ? -k_Out : k_Out;
    }

    explicit operator float() const noexcept
    {
        const bool k_Neg = IsNegative();
        std::array<uint64_t, 4> mag = k_Neg ? NegWords(m_Words) : m_Words;
        int shift = 0;
        while ((mag[1] | mag[2] | mag[3]) != 0ULL || (mag[0] >> 24U) != 0ULL)
        {
            const uint64_t k_Sticky = mag[0] & 1ULL;
            mag = ShrWords(mag, 1U, false);
            mag[0] |= k_Sticky;
            ++shift;
        }
        const double k_Out = std::ldexp(static_cast<double>(mag[0]), shift);
        return static_cast<float>(k_Neg ? -k_Out : k_Out);
    }

    constexpr auto operator+() const noexcept -> PortableWide
    {
        return *this;
    }
    constexpr auto operator-() const noexcept -> PortableWide
    {
        return FromWords(NegWords(m_Words));
    }
    constexpr auto operator~() const noexcept -> PortableWide
    {
        return FromWords({~m_Words[0], ~m_Words[1], ~m_Words[2], ~m_Words[3]});
    }

    constexpr auto operator+=(const PortableWide& rhs) noexcept -> PortableWide&
    {
        m_Words = AddWords(m_Words, rhs.m_Words);
        return *this;
    }
    constexpr auto operator-=(const PortableWide& rhs) noexcept -> PortableWide&
    {
        m_Words = SubWords(m_Words, rhs.m_Words);
        return *this;
    }
    constexpr auto operator*=(const PortableWide& rhs) noexcept -> PortableWide&
    {
        m_Words = MulWords(m_Words, rhs.m_Words);
        return *this;
    }
    constexpr auto operator/=(const PortableWide& rhs) noexcept -> PortableWide&
    {
        *this = *this / rhs;
        return *this;
    }
    constexpr auto operator%=(const PortableWide& rhs) noexcept -> PortableWide&
    {
        *this = *this % rhs;
        return *this;
    }
    constexpr auto operator&=(const PortableWide& rhs) noexcept -> PortableWide&
    {
        for (size_t i = 0; i < 4; ++i)
        {
            m_Words[i] &= rhs.m_Words[i];
        }
        return *this;
    }
    constexpr auto operator|=(const PortableWide& rhs) noexcept -> PortableWide&
    {
        for (size_t i = 0; i < 4; ++i)
        {
            m_Words[i] |= rhs.m_Words[i];
        }
        return *this;
    }
    constexpr auto operator^=(const PortableWide& rhs) noexcept -> PortableWide&
    {
        for (size_t i = 0; i < 4; ++i)
        {
            m_Words[i] ^= rhs.m_Words[i];
        }
        return *this;
    }
    template <std::integral T>
    constexpr auto operator<<=(T shift) noexcept -> PortableWide&
    {
        m_Words = ShlWords(m_Words, static_cast<unsigned>(shift));
        return *this;
    }
    template <std::integral T>
    constexpr auto operator>>=(T shift) noexcept -> PortableWide&
    {
        m_Words = ShrWords(m_Words, static_cast<unsigned>(shift), Signed);
        return *this;
    }
    constexpr auto operator++() noexcept -> PortableWide&
    {
        *this += PortableWide{1};
        return *this;
    }
    constexpr auto operator--() noexcept -> PortableWide&
    {
        *this -= PortableWide{1};
        return *this;
    }

    friend constexpr auto operator==(const PortableWide& a, const PortableWide& b) noexcept -> bool
    {
        return a.m_Words == b.m_Words;
    }
    friend constexpr auto operator<=>(const PortableWide& a, const PortableWide& b) noexcept -> std::strong_ordering
    {
        if constexpr (Signed)
        {
            const bool k_An = a.IsNegative();
            const bool k_Bn = b.IsNegative();
            if (k_An != k_Bn)
            {
                return k_An ? std::strong_ordering::less : std::strong_ordering::greater;
            }
        }
        return CmpUnsigned(a.m_Words, b.m_Words);
    }

    template <std::integral T>
    friend constexpr auto operator==(const PortableWide& a, T b) noexcept -> bool
    {
        return a == PortableWide(b);
    }
    template <std::integral T>
    friend constexpr auto operator<=>(const PortableWide& a, T b) noexcept -> std::strong_ordering
    {
        return a <=> PortableWide(b);
    }

    friend constexpr auto operator+(const PortableWide& a, const PortableWide& b) noexcept -> PortableWide
    {
        return FromWords(AddWords(a.m_Words, b.m_Words));
    }
    friend constexpr auto operator-(const PortableWide& a, const PortableWide& b) noexcept -> PortableWide
    {
        return FromWords(SubWords(a.m_Words, b.m_Words));
    }
    friend constexpr auto operator*(const PortableWide& a, const PortableWide& b) noexcept -> PortableWide
    {
        return FromWords(MulWords(a.m_Words, b.m_Words));
    }
    friend constexpr auto operator/(const PortableWide& a, const PortableWide& b) noexcept -> PortableWide
    {
        if constexpr (Signed)
        {
            const bool k_An = a.IsNegative();
            const bool k_Bn = b.IsNegative();
            const auto [k_Q, k_Rem] =
                DivModUnsigned(k_An ? NegWords(a.m_Words) : a.m_Words, k_Bn ? NegWords(b.m_Words) : b.m_Words);
            (void)k_Rem;
            return FromWords(k_An != k_Bn ? NegWords(k_Q) : k_Q);
        }
        return FromWords(DivModUnsigned(a.m_Words, b.m_Words).first);
    }
    friend constexpr auto operator%(const PortableWide& a, const PortableWide& b) noexcept -> PortableWide
    {
        if constexpr (Signed)
        {
            const bool k_An = a.IsNegative();
            const bool k_Bn = b.IsNegative();
            const auto [k_Q, k_Rem] =
                DivModUnsigned(k_An ? NegWords(a.m_Words) : a.m_Words, k_Bn ? NegWords(b.m_Words) : b.m_Words);
            (void)k_Q;
            return FromWords(k_An ? NegWords(k_Rem) : k_Rem);
        }
        return FromWords(DivModUnsigned(a.m_Words, b.m_Words).second);
    }
    friend constexpr auto operator&(const PortableWide& a, const PortableWide& b) noexcept -> PortableWide
    {
        return FromWords({a.m_Words[0] & b.m_Words[0], a.m_Words[1] & b.m_Words[1], a.m_Words[2] & b.m_Words[2],
                          a.m_Words[3] & b.m_Words[3]});
    }
    friend constexpr auto operator|(const PortableWide& a, const PortableWide& b) noexcept -> PortableWide
    {
        return FromWords({a.m_Words[0] | b.m_Words[0], a.m_Words[1] | b.m_Words[1], a.m_Words[2] | b.m_Words[2],
                          a.m_Words[3] | b.m_Words[3]});
    }
    friend constexpr auto operator^(const PortableWide& a, const PortableWide& b) noexcept -> PortableWide
    {
        return FromWords({a.m_Words[0] ^ b.m_Words[0], a.m_Words[1] ^ b.m_Words[1], a.m_Words[2] ^ b.m_Words[2],
                          a.m_Words[3] ^ b.m_Words[3]});
    }
    template <std::integral T>
    friend constexpr auto operator<<(const PortableWide& a, T shift) noexcept -> PortableWide
    {
        return FromWords(ShlWords(a.m_Words, static_cast<unsigned>(shift)));
    }
    template <std::integral T>
    friend constexpr auto operator>>(const PortableWide& a, T shift) noexcept -> PortableWide
    {
        return FromWords(ShrWords(a.m_Words, static_cast<unsigned>(shift), Signed));
    }

    template <std::integral T>
    friend constexpr auto operator+(const PortableWide& a, T b) noexcept -> PortableWide
    {
        return a + PortableWide(b);
    }
    template <std::integral T>
    friend constexpr auto operator+(T a, const PortableWide& b) noexcept -> PortableWide
    {
        return PortableWide(a) + b;
    }
    template <std::integral T>
    friend constexpr auto operator-(const PortableWide& a, T b) noexcept -> PortableWide
    {
        return a - PortableWide(b);
    }
    template <std::integral T>
    friend constexpr auto operator-(T a, const PortableWide& b) noexcept -> PortableWide
    {
        return PortableWide(a) - b;
    }
    template <std::integral T>
    friend constexpr auto operator*(const PortableWide& a, T b) noexcept -> PortableWide
    {
        return a * PortableWide(b);
    }
    template <std::integral T>
    friend constexpr auto operator*(T a, const PortableWide& b) noexcept -> PortableWide
    {
        return PortableWide(a) * b;
    }
    template <std::integral T>
    friend constexpr auto operator/(const PortableWide& a, T b) noexcept -> PortableWide
    {
        return a / PortableWide(b);
    }
    template <std::integral T>
    friend constexpr auto operator/(T a, const PortableWide& b) noexcept -> PortableWide
    {
        return PortableWide(a) / b;
    }
    template <std::integral T>
    friend constexpr auto operator%(const PortableWide& a, T b) noexcept -> PortableWide
    {
        return a % PortableWide(b);
    }
    template <std::integral T>
    friend constexpr auto operator%(T a, const PortableWide& b) noexcept -> PortableWide
    {
        return PortableWide(a) % b;
    }
    template <std::integral T>
    friend constexpr auto operator&(const PortableWide& a, T b) noexcept -> PortableWide
    {
        return a & PortableWide(b);
    }
    template <std::integral T>
    friend constexpr auto operator&(T a, const PortableWide& b) noexcept -> PortableWide
    {
        return PortableWide(a) & b;
    }
    template <std::integral T>
    friend constexpr auto operator|(const PortableWide& a, T b) noexcept -> PortableWide
    {
        return a | PortableWide(b);
    }
    template <std::integral T>
    friend constexpr auto operator|(T a, const PortableWide& b) noexcept -> PortableWide
    {
        return PortableWide(a) | b;
    }
    template <std::integral T>
    friend constexpr auto operator^(const PortableWide& a, T b) noexcept -> PortableWide
    {
        return a ^ PortableWide(b);
    }
    template <std::integral T>
    friend constexpr auto operator^(T a, const PortableWide& b) noexcept -> PortableWide
    {
        return PortableWide(a) ^ b;
    }
};
} // namespace Detail

// Host integer for constants (D44): operands lie in [-2^127, 2^128 - 1] (i128
// min .. u128 max), so every fold intermediate (sums < 2^129, bounded products,
// `(a & mask) << 127` < 2^255) fits and the final range check is exact. Uses
// native Clang _BitInt(256) where supported (x86_64) and PortableWide on hosts
// with __BITINT_MAXWIDTH__ < 256 (e.g. AArch64).
#if defined(__BITINT_MAXWIDTH__) && __BITINT_MAXWIDTH__ >= 256 && !defined(AGNI_FORCE_PORTABLE_WIDE)
using Wide = _BitInt(256);
using UnsignedWide = unsigned _BitInt(256);
#else
using Wide = Detail::PortableWide<true>;
using UnsignedWide = Detail::PortableWide<false>;
#endif
// Compact host constant (16 bytes instead of 48 bytes, preserving 16-byte
// alignment): values fitting in int64_t (99.99% of constants) are stored inline
// with zero heap allocation; wider 128/256-bit constants spill to a
// 16-byte-aligned heap Wide.
class alignas(16) WideConstant
{
    struct alignas(16) HeapWide
    {
        Wide m_Value;
    };
    union
    {
        int64_t m_SmallValue = 0;
        HeapWide* m_BigValue;
    };
    uint8_t m_State = 0; // 0 = absent, 1 = inline int64_t, 2 = heap HeapWide*

    void AssignWide(Wide v)
    {
        if (v >= static_cast<Wide>(INT64_MIN) && v <= static_cast<Wide>(INT64_MAX))
        {
            if (m_State == 2)
            {
                delete m_BigValue;
            }
            m_SmallValue = static_cast<int64_t>(v);
            m_State = 1;
        }
        else
        {
            if (m_State == 2)
            {
                m_BigValue->m_Value = v;
            }
            else
            {
                // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) -- Union member owns HeapWide when m_State == 2.
                m_BigValue = new HeapWide{v};
                m_State = 2;
            }
        }
    }

public:
    WideConstant() noexcept = default;
    explicit WideConstant(Wide value)
    {
        AssignWide(value);
    }
    WideConstant(const WideConstant& other)
    {
        if (other.m_State == 1)
        {
            m_SmallValue = other.m_SmallValue;
            m_State = 1;
        }
        else if (other.m_State == 2)
        {
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) -- Union member owns HeapWide when m_State == 2.
            m_BigValue = new HeapWide{other.m_BigValue->m_Value};
            m_State = 2;
        }
    }
    WideConstant(WideConstant&& other) noexcept : m_State(other.m_State)
    {
        if (m_State == 1)
        {
            m_SmallValue = other.m_SmallValue;
        }
        else if (m_State == 2)
        {
            m_BigValue = other.m_BigValue;
            other.m_BigValue = nullptr;
            other.m_State = 0;
        }
    }
    ~WideConstant()
    {
        if (m_State == 2)
        {
            delete m_BigValue;
        }
    }
    auto operator=(const WideConstant& other) -> WideConstant&
    {
        if (this != &other)
        {
            if (other.m_State == 0)
            {
                Reset();
            }
            else if (other.m_State == 1)
            {
                if (m_State == 2)
                {
                    delete m_BigValue;
                }
                m_SmallValue = other.m_SmallValue;
                m_State = 1;
            }
            else
            {
                AssignWide(other.m_BigValue->m_Value);
            }
        }
        return *this;
    }
    auto operator=(WideConstant&& other) noexcept -> WideConstant&
    {
        if (this != &other)
        {
            if (m_State == 2)
            {
                delete m_BigValue;
            }
            m_State = other.m_State;
            if (m_State == 1)
            {
                m_SmallValue = other.m_SmallValue;
            }
            else if (m_State == 2)
            {
                m_BigValue = other.m_BigValue;
                other.m_BigValue = nullptr;
                other.m_State = 0;
            }
        }
        return *this;
    }
    auto operator=(Wide next) -> WideConstant&
    {
        AssignWide(next);
        return *this;
    }
    explicit operator bool() const noexcept
    {
        return m_State != 0;
    }
    auto operator*() const noexcept -> Wide
    {
        return m_State == 2 ? m_BigValue->m_Value : static_cast<Wide>(m_SmallValue);
    }
    void Reset() noexcept
    {
        if (m_State == 2)
        {
            delete m_BigValue;
        }
        m_SmallValue = 0;
        m_State = 0;
    }
};
auto Minimum(const Type& type) -> Wide;
auto Maximum(const Type& type) -> Wide;
auto F32OverflowInteger() -> const Wide&;
auto RoundFloating(double value, const Type& type) -> double;
// H7.2: the largest finite f16 / bf16 (nothing for other types); whether
// `value` lies exactly halfway between two neighbouring values of that format
// (a literal needs its decimal there).
auto HalfMax(const Type& type) -> std::optional<double>;
auto HalfMidpoint(double value, const Type& type) -> bool;
auto IntegerToFloating(Wide value, const Type& type) -> double;
auto FloatingInIntegerRange(double value, const Type& type) -> bool;
auto FloatingBits(double value) -> std::string;

} // namespace Agni
