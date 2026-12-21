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
        bits |= (1u << 0);
    }
    if (t.m_Cleanup)
    {
        bits |= (1u << 1);
    }
    if (t.m_Destructor)
    {
        bits |= (1u << 2);
    }
    if (t.m_Enumeration)
    {
        bits |= (1u << 3);
    }
    if (t.m_Results)
    {
        bits |= (1u << 4);
    }
    if (t.m_Parametric)
    {
        bits |= (1u << 5);
    }
    if (t.m_NeverDrops)
    {
        bits |= (1u << 6);
    }
    if (t.m_InteriorRoot)
    {
        bits |= (1u << 7);
    }
    if (t.m_Interior)
    {
        bits |= (1u << 8);
    }
    if (t.m_Borrows)
    {
        bits |= (1u << 9);
    }
    if (t.m_MutableBorrows)
    {
        bits |= (1u << 10);
    }
    if (t.m_LoanDrop)
    {
        bits |= (1u << 11);
    }
    if (t.m_LinearRoot)
    {
        bits |= (1u << 12);
    }
    if (t.m_Linear)
    {
        bits |= (1u << 13);
    }
    if (t.m_ReleasedLinear)
    {
        bits |= (1u << 14);
    }
    if (t.m_Share)
    {
        bits |= (1u << 15);
    }
    if (t.m_Transfer)
    {
        bits |= (1u << 16);
    }
    if (t.m_ReloadSafe)
    {
        bits |= (1u << 17);
    }
    if (t.m_Plain)
    {
        bits |= (1u << 18);
    }
    if (t.m_ZeroValid)
    {
        bits |= (1u << 19);
    }
    if (t.m_Fixed)
    {
        bits |= (1u << 24);
    }
    return bits;
}

inline auto UnpackTraits(uint32_t bits) noexcept -> TypeTraits
{
    TypeTraits t;
    t.m_Literal = static_cast<LiteralRole>((bits >> 20u) & 0xFu);
    t.m_Copyable = (bits & (1u << 0)) != 0;
    t.m_Cleanup = (bits & (1u << 1)) != 0;
    t.m_Destructor = (bits & (1u << 2)) != 0;
    t.m_Enumeration = (bits & (1u << 3)) != 0;
    t.m_Results = (bits & (1u << 4)) != 0;
    t.m_Parametric = (bits & (1u << 5)) != 0;
    t.m_NeverDrops = (bits & (1u << 6)) != 0;
    t.m_InteriorRoot = (bits & (1u << 7)) != 0;
    t.m_Interior = (bits & (1u << 8)) != 0;
    t.m_Borrows = (bits & (1u << 9)) != 0;
    t.m_MutableBorrows = (bits & (1u << 10)) != 0;
    t.m_LoanDrop = (bits & (1u << 11)) != 0;
    t.m_LinearRoot = (bits & (1u << 12)) != 0;
    t.m_Linear = (bits & (1u << 13)) != 0;
    t.m_ReleasedLinear = (bits & (1u << 14)) != 0;
    t.m_Share = (bits & (1u << 15)) != 0;
    t.m_Transfer = (bits & (1u << 16)) != 0;
    t.m_ReloadSafe = (bits & (1u << 17)) != 0;
    t.m_Plain = (bits & (1u << 18)) != 0;
    t.m_ZeroValid = (bits & (1u << 19)) != 0;
    t.m_Fixed = (bits & (1u << 24)) != 0;
    return t;
}

} // namespace Agni::SyntaxCodecInternal
