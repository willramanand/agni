#include "support/json_escape/JsonEscape.hpp"

#include <array>
#include <cstddef>
#include <string>
#include <string_view>

namespace Agni::Support
{

void AppendJsonString(std::string& out, std::string_view value) noexcept
{
    static constexpr std::array<char, 16> k_Hex = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                   '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    out += '"';
    for (const char k_Raw : value)
    {
        const auto k_Byte = static_cast<unsigned char>(k_Raw);
        if (k_Byte == '"')
        {
            out += "\\\"";
        }
        else if (k_Byte == '\\')
        {
            out += "\\\\";
        }
        else if (k_Byte == '\n')
        {
            out += "\\n";
        }
        else if (k_Byte == '\r')
        {
            out += "\\r";
        }
        else if (k_Byte == '\t')
        {
            out += "\\t";
        }
        else if (k_Byte < 0x20U)
        {
            out += "\\u00";
            out += k_Hex[static_cast<std::size_t>(k_Byte >> 4U)];
            out += k_Hex[static_cast<std::size_t>(k_Byte & 0x0fU)];
        }
        else
        {
            out += k_Raw;
        }
    }
    out += '"';
}

[[nodiscard]]
auto JsonString(std::string_view value) noexcept -> std::string
{
    std::string out;
    out.reserve(value.size() + 2);
    AppendJsonString(out, value);
    return out;
}

} // namespace Agni::Support
