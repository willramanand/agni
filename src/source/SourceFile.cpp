#include "source/SourceFile.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "Utf8.h"

namespace Agni
{

auto Source::Position(size_t byte) const -> std::pair<size_t, size_t>
{
    const size_t k_End = std::min(byte, m_Text.size());
    size_t line = 1;
    size_t start = 0;
    if (!m_LineStarts.empty() && m_IndexedSize == m_Text.size())
    {
        // Last line start <= end; a '\n' at end - 1 starts the line at end, as the
        // scan below does.
        const auto k_It = std::upper_bound(m_LineStarts.begin(), m_LineStarts.end(), k_End);
        line = static_cast<size_t>(k_It - m_LineStarts.begin());
        start = *(k_It - 1);
    }
    else
    {
        // Not validated (or text replaced since): diagnostics-only path, scan from
        // the start.
        for (size_t i = 0; i < k_End; ++i)
        {
            if (m_Text[i] == '\n')
            {
                ++line;
                start = i + 1;
            }
        }
    }
    size_t column = 1;
    for (size_t i = start; i < k_End; ++i)
    {
        if ((static_cast<unsigned char>(m_Text[i]) & 0xC0U) != 0x80U)
        {
            ++column;
        }
    }
    return {line, column};
}
void Source::IndexLines()
{
    m_LineStarts.assign(1, 0);
    for (size_t i = 0; i < m_Text.size(); ++i)
    {
        if (m_Text[i] == '\n')
        {
            m_LineStarts.push_back(static_cast<uint32_t>(i + 1));
        }
    }
    m_IndexedSize = m_Text.size();
}
auto Source::Locate(Span span) const -> Location
{
    return {m_Path, span, Position(span.m_Start), Position(span.m_End)};
}
auto Source::TryValidate() -> bool
{
    if (m_Text.size() > SourceSizeLimit())
    {
        RecordFailure(*this, Diagnostic{"E0002", "source exceeds " + SourceSizeLimitText(), {0, 0}, Locate({0, 0})});
        return false;
    }
    size_t offset = 0;
    while (offset < m_Text.size())
    {
        if (static_cast<unsigned char>(m_Text[offset]) < 0x80U)
        {
            ++offset;
            continue;
        }
        const size_t k_Remaining = std::min<size_t>(4U, m_Text.size() - offset);
        std::array<unsigned char, 4> bytes{};
        for (size_t i = 0; i < k_Remaining; ++i)
        {
            bytes[i] = static_cast<unsigned char>(m_Text[offset + i]);
        }
        const AgniUtf8Scalar k_Scalar = agni_utf8_decode(bytes.data(), k_Remaining);
        if (k_Scalar.width == 0)
        {
            const Span k_Span{offset, offset + 1};
            RecordFailure(*this, Diagnostic{"E0001", "source is not valid UTF-8", k_Span, Locate(k_Span)});
            return false;
        }
        offset += k_Scalar.width;
    }
    IndexLines();
    return true;
}

} // namespace Agni
