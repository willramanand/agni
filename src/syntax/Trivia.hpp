#pragma once

#include "source/Span.hpp"

namespace Agni
{

struct Trivia
{
    enum class Kind
    {
        Whitespace,
        LineComment,
        BlockComment,
        ByteOrderMark
    };
    Kind m_Kind{};
    Span m_Span;
};

} // namespace Agni
