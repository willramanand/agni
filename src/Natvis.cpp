#include "Natvis.hpp"

#include "model/Display.hpp"

namespace Agni
{
namespace
{
auto Escape(std::string_view text) -> std::string
{
    std::string out;
    out.reserve(text.size());
    for (const char k_C : text)
    {
        switch (k_C)
        {
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '&':
            out += "&amp;";
            break;
        case '"':
            out += "&quot;";
            break;
        case '\'':
            out += "&apos;";
            break;
        default:
            out += k_C;
        }
    }
    return out;
}
} // namespace

auto NatvisFor(const Program& program, std::string_view fixed) -> std::string
{
    std::string entries;
    if (program.m_Enumerations)
    {
        std::vector<std::pair<std::string_view, const Enumeration*>> ordered;
        ordered.reserve(program.m_Enumerations->size());
        for (const auto& [k_Key, k_Enumeration] : *program.m_Enumerations)
        {
            ordered.emplace_back(k_Key, k_Enumeration);
        }
        std::ranges::sort(ordered,
                          [](const auto& a, const auto& b)
                          {
                              return a.first < b.first;
                          });
        for (const auto& [k_Key, k_Enumeration] : ordered)
        {
            (void)k_Key;
            if (!k_Enumeration || k_Enumeration->m_Poisoned || k_Enumeration->m_Placeholder)
            {
                continue;
            }
            // `Result<T, E>` shapes are listed here too; the fixed `Result<*,*>` entry owns them.
            bool resultShape = false;
            for (const auto& shape : program.m_ResultShapes)
            {
                resultShape = resultShape || shape.get() == k_Enumeration;
            }
            if (resultShape)
            {
                continue;
            }
            bool payload = false;
            for (const auto& variant : k_Enumeration->m_Variants)
            {
                payload = payload || !variant.m_Fields.empty();
            }
            if (!payload)
            {
                continue; // a C-like enum is a CodeView enumeration: shown by name already
            }
            // D296 shape: `{tag, <Variant>: {fields}...}`, fieldless variants have no member.
            entries.append("  <Type Name=\"").append(Escape(DisplayType(k_Enumeration->m_Type))).append("\">\n");
            std::string expand;
            for (size_t i = 0; i < k_Enumeration->m_Variants.size(); ++i)
            {
                const auto& variant = k_Enumeration->m_Variants[i];
                const auto k_Condition = "tag == " + std::to_string(i);
                const auto k_Name = Escape(variant.m_Name);
                entries.append("    <DisplayString Condition=\"").append(k_Condition).append("\">");
                entries.append(k_Name);
                if (variant.m_Fields.empty())
                {
                    entries.append("</DisplayString>\n");
                    continue;
                }
                entries.append(" {").append(k_Name).append("}</DisplayString>\n");
                expand.append("      <ExpandedItem Condition=\"").append(k_Condition).append("\">");
                expand.append(k_Name).append("</ExpandedItem>\n");
            }
            entries.append("    <Expand>\n      <Item Name=\"[variant]\">tag</Item>\n");
            entries.append(expand).append("    </Expand>\n  </Type>\n");
        }
    }
    // The marker alone (line endings may be CRLF in a checkout).
    constexpr std::string_view k_Marker = "<!-- agni:enums -->";
    std::string out(fixed);
    if (const auto k_At = out.find(k_Marker); k_At != std::string::npos)
    {
        out.replace(k_At, k_Marker.size(), entries);
    }
    return out;
}
} // namespace Agni
