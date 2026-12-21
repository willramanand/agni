#pragma once

#include <cstddef>
#include <string>

namespace Agni
{
struct Unit;
auto CanImportName(const Unit& unit, const std::string& name) -> bool;
// The parser gives flat imports a declaration span, but a grouped import
// has a separate span for each item. Never insert inside a group.
struct ImportInsertion
{
    size_t m_At = 0;
    bool m_Top = false;
    bool m_Crlf = false;
    bool m_InlineCode = false;
    [[nodiscard]]
    auto Line(const std::string& import) const -> std::string
    {
        const std::string k_Newline = m_Crlf ? "\r\n" : "\n";
        return m_Top ? import + k_Newline : k_Newline + import + (m_InlineCode ? k_Newline : "");
    }
};
auto ImportPosition(const std::string& text, size_t lastImportEnd) -> ImportInsertion;
} // namespace Agni
