#pragma once

#include <cstdint>

#include "language/LangItems.hpp"
#include "model/Traits.hpp"

namespace Agni::SyntaxCodecInternal
{

inline auto PackTraits(const TypeTraits& t) noexcept -> uint32_t
{
    uint32_t bits = (static_cast<uint32_t>(t.m_Literal) & 0xFu) << 20u;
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
    if (t.m_Fixed)
    {
        bits |= (1u << 24u);
    }
    return bits;
}

inline auto UnpackTraits(uint32_t bits) noexcept -> TypeTraits
{
    TypeTraits t;
    t.m_Literal = static_cast<LiteralRole>((bits >> 20u) & 0xFu);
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
    t.m_Fixed = (bits & (1u << 24u)) != 0;
    return t;
}

} // namespace Agni::SyntaxCodecInternal
