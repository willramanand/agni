#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace Agni
{

struct Type;
// Host integer for constants (D44): operands lie in [-2^127, 2^128 - 1] (i128
// min .. u128 max), so every fold intermediate (sums < 2^129, bounded products,
// `(a & mask) << 127` < 2^255) fits and the final range check is exact. Clang
// C++ extension (warns only under -pedantic).
using Wide = _BitInt(256);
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
