#pragma once

#include <cstddef>
#include <string>
#include <utility>

namespace Agni
{

// Half-open UTF-8 byte offsets into one source snapshot.
struct Span
{
    std::size_t m_Start = 0, end = 0;
};

// The same byte range with one-based line and Unicode scalar columns.
struct Location
{
    std::string m_File;
    Span m_Bytes;
    std::pair<std::size_t, std::size_t> m_Start, end;
};

} // namespace Agni
