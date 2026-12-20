#include "natvis.hpp"

#include "model/Display.hpp"

namespace Agni {
namespace {
std::string escape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        switch (c) {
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
            out += c;
        }
    }
    return out;
}
} // namespace

std::string natvis_for(const Program& program, std::string_view fixed) {
    std::string entries;
    if (program.m_Enumerations) {
        std::vector<std::pair<std::string_view, const Enumeration*>> ordered;
        ordered.reserve(program.m_Enumerations->size());
        for (const auto& [key, enumeration] : *program.m_Enumerations) {
            ordered.emplace_back(key, enumeration);
        }
        std::ranges::sort(ordered, [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& [key, enumeration] : ordered) {
            (void)key;
            if (!enumeration || enumeration->m_Poisoned || enumeration->m_Placeholder) {
                continue;
            }
            // `Result<T, E>` shapes are listed here too; the fixed `Result<*,*>` entry owns them.
            bool result_shape = false;
            for (const auto& shape : program.m_ResultShapes) {
                result_shape = result_shape || shape.get() == enumeration;
            }
            if (result_shape) {
                continue;
            }
            bool payload = false;
            for (const auto& variant : enumeration->m_Variants) {
                payload = payload || !variant.m_Fields.empty();
            }
            if (!payload) {
                continue; // a C-like enum is a CodeView enumeration: shown by name already
            }
            // D296 shape: `{tag, <Variant>: {fields}...}`, fieldless variants have no member.
            entries.append("  <Type Name=\"")
                .append(escape(DisplayType(enumeration->m_Type)))
                .append("\">\n");
            std::string expand;
            for (size_t i = 0; i < enumeration->m_Variants.size(); ++i) {
                const auto& variant = enumeration->m_Variants[i];
                const auto condition = "tag == " + std::to_string(i);
                const auto name = escape(variant.m_Name);
                entries.append("    <DisplayString Condition=\"").append(condition).append("\">");
                entries.append(name);
                if (variant.m_Fields.empty()) {
                    entries.append("</DisplayString>\n");
                    continue;
                }
                entries.append(" {").append(name).append("}</DisplayString>\n");
                expand.append("      <ExpandedItem Condition=\"").append(condition).append("\">");
                expand.append(name).append("</ExpandedItem>\n");
            }
            entries.append("    <Expand>\n      <Item Name=\"[variant]\">tag</Item>\n");
            entries.append(expand).append("    </Expand>\n  </Type>\n");
        }
    }
    // The marker alone (line endings may be CRLF in a checkout).
    constexpr std::string_view marker = "<!-- crux:enums -->";
    std::string out(fixed);
    if (const auto at = out.find(marker); at != std::string::npos) {
        out.replace(at, marker.size(), entries);
    }
    return out;
}
} // namespace Agni
