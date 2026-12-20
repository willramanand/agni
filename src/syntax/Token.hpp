#pragma once

#include <string>

#include "source/Span.hpp"

namespace Agni
{

struct Token
{
    std::string m_Text;
    Span m_Span;
    enum Kind
    {
        Word,
        Number,
        FloatNumber,
        Symbol,
        End,
        Text,
        Char
    } m_Kind;
};

} // namespace Agni
