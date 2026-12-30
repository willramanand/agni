#include "support/json_escape/JsonEscape.hpp"

#include <string>
#include <string_view>

auto main() -> int
{
    if (Agni::Support::JsonString("") != "\"\"")
    {
        return 1;
    }

    if (Agni::Support::JsonString("plain-ascii") != "\"plain-ascii\"")
    {
        return 2;
    }

    const std::string_view k_Control{"\0\b\f\n\r\t\"\\\x1f", 9};
    constexpr std::string_view k_ExpectedControl = R"("\u0000\u0008\u000c\n\r\t\"\\\u001f")";
    if (Agni::Support::JsonString(k_Control) != k_ExpectedControl)
    {
        return 3;
    }

    std::string combined = "prefix:";
    Agni::Support::AppendJsonString(combined, "a\"b\\c\n\x01");
    if (combined != R"(prefix:"a\"b\\c\n\u0001")")
    {
        return 4;
    }

    const std::string_view k_Utf8 = "\xf0\x9f\x9a\x80";
    if (Agni::Support::JsonString(k_Utf8) != "\"\xf0\x9f\x9a\x80\"")
    {
        return 5;
    }

    // Verify all bytes 0x00..0x1f use lowercase 4-digit unicode escapes except \n, \r, \t.
    for (unsigned byte = 0; byte < 0x20U; ++byte)
    {
        if (byte == '\n' || byte == '\r' || byte == '\t')
        {
            continue;
        }
        const auto k_Character = static_cast<char>(byte);
        const auto k_Encoded = Agni::Support::JsonString(std::string_view(&k_Character, 1));
        if (k_Encoded.size() != 8 || !k_Encoded.starts_with("\"\\u00") || !k_Encoded.ends_with('"'))
        {
            return 6;
        }
    }

    return 0;
}
