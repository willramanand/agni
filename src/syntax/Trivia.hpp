#pragma once

#include "source/Span.hpp"

namespace Agni
{

struct Trivia
{
    enum Kind
    {
        Whitespace,
        LineComment,
        BlockComment,
        ByteOrderMark
    } m_Kind;
    Span m_Span;
};

} // namespace Agni
