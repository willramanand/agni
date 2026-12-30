#include "protocol/Json.hpp"

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "support/json_escape/JsonEscape.hpp"
#include "Utf8.h"

namespace Agni::Protocol
{

namespace
{

[[nodiscard]]
auto ValidateUtf8(std::string_view input) noexcept -> AgniUtf8Validation
{
    AgniUtf8Validation result{1, 0, 0};
    while (result.error_offset < input.size())
    {
        const auto k_First = static_cast<unsigned char>(input[result.error_offset]);
        if (k_First < 0x80U)
        {
            ++result.error_offset;
            ++result.scalar_count;
            continue;
        }
        std::array<unsigned char, 4> chunk{};
        const size_t k_Remaining = input.size() - result.error_offset;
        const size_t k_Count = k_Remaining < chunk.size() ? k_Remaining : chunk.size();
        for (size_t i = 0; i < k_Count; ++i)
        {
            chunk[i] = static_cast<unsigned char>(input[result.error_offset + i]);
        }
        const AgniUtf8Scalar k_Scalar = agni_utf8_decode(chunk.data(), k_Count);
        if (k_Scalar.width == 0)
        {
            result.valid = 0;
            return result;
        }
        result.error_offset += k_Scalar.width;
        ++result.scalar_count;
    }
    return result;
}

} // namespace

auto Json::Boolean(bool value) noexcept -> Json
{
    Json result;
    result.m_Kind = Kind::Boolean;
    result.m_Boolean = value;
    return result;
}

auto Json::Number(int64_t value) noexcept -> Json
{
    Json result;
    result.m_Kind = Kind::Number;
    result.m_Text = std::to_string(value);
    return result;
}

auto Json::String(std::string value) noexcept -> Json
{
    Json result;
    result.m_Kind = Kind::String;
    result.m_Text = std::move(value);
    return result;
}

auto Json::Array() noexcept -> Json
{
    Json result;
    result.m_Kind = Kind::Array;
    return result;
}

auto Json::Object() noexcept -> Json
{
    Json result;
    result.m_Kind = Kind::Object;
    return result;
}

auto Json::Integer() const noexcept -> std::optional<int64_t>
{
    if (m_Kind != Kind::Number)
    {
        return {};
    }
    int64_t value = 0;
    const auto* const k_End = m_Text.data() + m_Text.size();
    auto [at, error] = std::from_chars(m_Text.data(), k_End, value);
    if (error != std::errc{} || at != k_End)
    {
        return {};
    }
    return value;
}

auto Json::Get(std::string_view key) const noexcept -> const Json*
{
    if (m_Kind != Kind::Object)
    {
        return nullptr;
    }
    for (const auto& [k_Name, k_Value] : m_Members)
    {
        if (k_Name == key)
        {
            return &k_Value;
        }
    }
    return nullptr;
}

auto Json::StringAt(std::string_view key) const noexcept -> const std::string*
{
    const auto* const k_Value = Get(key);
    return k_Value != nullptr && k_Value->m_Kind == Kind::String ? &k_Value->m_Text : nullptr;
}

auto Json::IntegerAt(std::string_view key) const noexcept -> std::optional<int64_t>
{
    const auto* const k_Value = Get(key);
    return k_Value != nullptr ? k_Value->Integer() : std::nullopt;
}

auto Json::Set(std::string key, Json value) noexcept -> Json&
{
    for (auto& [name, existing] : m_Members)
    {
        if (name == key)
        {
            existing = std::move(value);
            return *this;
        }
    }
    m_Members.emplace_back(std::move(key), std::move(value));
    return *this;
}

auto Json::Push(Json value) noexcept -> Json&
{
    m_Items.push_back(std::move(value));
    return *this;
}

void Json::Dump(std::string& out) const noexcept
{
    switch (m_Kind)
    {
    case Kind::Null:
        out += "null";
        break;
    case Kind::Boolean:
        out += m_Boolean ? "true" : "false";
        break;
    case Kind::Number:
        out += m_Text;
        break;
    case Kind::String:
        Agni::Support::AppendJsonString(out, m_Text);
        break;
    case Kind::Array:
        out += '[';
        for (size_t i = 0; i < m_Items.size(); ++i)
        {
            if (i != 0)
            {
                out += ',';
            }
            m_Items[i].Dump(out);
        }
        out += ']';
        break;
    case Kind::Object:
        out += '{';
        for (size_t i = 0; i < m_Members.size(); ++i)
        {
            if (i != 0)
            {
                out += ',';
            }
            Agni::Support::AppendJsonString(out, m_Members[i].first);
            out += ':';
            m_Members[i].second.Dump(out);
        }
        out += '}';
        break;
    }
}

auto Json::Dump() const noexcept -> std::string
{
    std::string out;
    Dump(out);
    return out;
}

class JsonParser
{
    template <typename Value>
    using ParseResult = std::expected<Value, std::string>;

    std::string_view m_Input;
    const JsonLimits& m_Limits;
    size_t m_At = 0;
    size_t m_Nodes = 0;

    [[nodiscard]]
    auto Fail(const std::string& message) const noexcept -> std::unexpected<std::string>
    {
        return std::unexpected(message + " at byte " + std::to_string(m_At));
    }

    void Space() noexcept
    {
        while (m_At < m_Input.size() &&
               (m_Input[m_At] == ' ' || m_Input[m_At] == '\t' || m_Input[m_At] == '\n' || m_Input[m_At] == '\r'))
        {
            ++m_At;
        }
    }

    auto Literal(std::string_view word) noexcept -> bool
    {
        if (m_Input.substr(m_At, word.size()) == word)
        {
            m_At += word.size();
            return true;
        }
        return false;
    }

    [[nodiscard]]
    auto Hex4() noexcept -> ParseResult<uint32_t>
    {
        if (m_At + 4 > m_Input.size())
        {
            return Fail("truncated unicode escape");
        }
        uint32_t value = 0;
        for (size_t i = 0; i < 4; ++i)
        {
            const char k_Ch = m_Input[m_At++];
            uint32_t digit = 0;
            if (k_Ch >= '0' && k_Ch <= '9')
            {
                digit = static_cast<uint32_t>(k_Ch - '0');
            }
            else if (k_Ch >= 'a' && k_Ch <= 'f')
            {
                digit = static_cast<uint32_t>(k_Ch - 'a' + 10);
            }
            else if (k_Ch >= 'A' && k_Ch <= 'F')
            {
                digit = static_cast<uint32_t>(k_Ch - 'A' + 10);
            }
            else
            {
                return Fail("invalid unicode escape");
            }
            value = value * 16 + digit;
        }
        return value;
    }

    [[nodiscard]]
    auto StringValue() noexcept -> ParseResult<std::string>
    {
        ++m_At; // opening quote
        std::string result;
        while (true)
        {
            if (m_At >= m_Input.size())
            {
                return Fail("unterminated string");
            }
            const char k_Ch = m_Input[m_At];
            if (k_Ch == '"')
            {
                ++m_At;
                break;
            }
            if (static_cast<unsigned char>(k_Ch) < 0x20U)
            {
                return Fail("control character in string");
            }
            if (k_Ch != '\\')
            {
                result += k_Ch;
                ++m_At;
            }
            else
            {
                ++m_At;
                if (m_At >= m_Input.size())
                {
                    return Fail("unterminated escape");
                }
                const char k_Esc = m_Input[m_At++];
                switch (k_Esc)
                {
                case '"':
                case '\\':
                case '/':
                    result += k_Esc;
                    break;
                case 'b':
                    result += '\b';
                    break;
                case 'f':
                    result += '\f';
                    break;
                case 'n':
                    result += '\n';
                    break;
                case 'r':
                    result += '\r';
                    break;
                case 't':
                    result += '\t';
                    break;
                case 'u':
                {
                    auto parsedPoint = Hex4();
                    if (!parsedPoint)
                    {
                        return std::unexpected(std::move(parsedPoint.error()));
                    }
                    uint32_t point = *parsedPoint;
                    if (point >= 0xd800U && point <= 0xdbffU)
                    {
                        if (!Literal("\\u"))
                        {
                            return Fail("unpaired surrogate escape");
                        }
                        auto parsedLow = Hex4();
                        if (!parsedLow)
                        {
                            return std::unexpected(std::move(parsedLow.error()));
                        }
                        const uint32_t k_Low = *parsedLow;
                        if (k_Low < 0xdc00U || k_Low > 0xdfffU)
                        {
                            return Fail("unpaired surrogate escape");
                        }
                        point = 0x10000U + ((point - 0xd800U) << 10U) + (k_Low - 0xdc00U);
                    }
                    else if (point >= 0xdc00U && point <= 0xdfffU)
                    {
                        return Fail("unpaired surrogate escape");
                    }
                    std::array<unsigned char, 4> encoded{};
                    const auto k_Width = agni_utf8_encode(point, encoded.data());
                    for (size_t i = 0; i < k_Width; ++i)
                    {
                        result.push_back(static_cast<char>(encoded[i]));
                    }
                    break;
                }
                default:
                    return Fail("invalid escape");
                }
            }
            if (result.size() > m_Limits.m_MaxString)
            {
                return Fail("string exceeds " + std::to_string(m_Limits.m_MaxString) + " bytes");
            }
        }
        return result;
    }

    [[nodiscard]]
    auto NumberValue(Json& value) noexcept -> ParseResult<void>
    {
        const auto k_Start = m_At;
        if (m_At < m_Input.size() && m_Input[m_At] == '-')
        {
            ++m_At;
        }
        const auto k_Digits = [&]() noexcept
        {
            const auto k_First = m_At;
            while (m_At < m_Input.size() && m_Input[m_At] >= '0' && m_Input[m_At] <= '9')
            {
                ++m_At;
            }
            return m_At - k_First;
        };
        const auto k_IntegralStart = m_At;
        const auto k_Integral = k_Digits();
        if (k_Integral == 0 || (k_Integral > 1 && m_Input[k_IntegralStart] == '0'))
        {
            return Fail("invalid number");
        }
        if (m_At < m_Input.size() && m_Input[m_At] == '.')
        {
            ++m_At;
            if (k_Digits() == 0)
            {
                return Fail("invalid number");
            }
        }
        if (m_At < m_Input.size() && (m_Input[m_At] == 'e' || m_Input[m_At] == 'E'))
        {
            ++m_At;
            if (m_At < m_Input.size() && (m_Input[m_At] == '+' || m_Input[m_At] == '-'))
            {
                ++m_At;
            }
            if (k_Digits() == 0)
            {
                return Fail("invalid number");
            }
        }
        if (m_At - k_Start > 64)
        {
            return Fail("number lexeme exceeds 64 bytes");
        }
        value.m_Kind = Json::Kind::Number;
        value.m_Text = std::string(m_Input.substr(k_Start, m_At - k_Start));
        return {};
    }

    [[nodiscard]]
    auto Node(Json& value, size_t depth) noexcept -> ParseResult<void>
    {
        if (++m_Nodes > m_Limits.m_MaxNodes)
        {
            return Fail("JSON value count exceeds " + std::to_string(m_Limits.m_MaxNodes));
        }
        if (depth > m_Limits.m_MaxDepth)
        {
            return Fail("JSON nesting exceeds depth " + std::to_string(m_Limits.m_MaxDepth));
        }
        Space();
        if (m_At >= m_Input.size())
        {
            return Fail("unexpected end of JSON");
        }
        const char k_Ch = m_Input[m_At];
        if (k_Ch == '{')
        {
            ++m_At;
            value.m_Kind = Json::Kind::Object;
            Space();
            if (m_At < m_Input.size() && m_Input[m_At] == '}')
            {
                ++m_At;
                return {};
            }
            while (true)
            {
                Space();
                if (m_At >= m_Input.size() || m_Input[m_At] != '"')
                {
                    return Fail("expected object key");
                }
                auto key = StringValue();
                if (!key)
                {
                    return std::unexpected(std::move(key.error()));
                }
                Space();
                if (m_At >= m_Input.size() || m_Input[m_At] != ':')
                {
                    return Fail("expected ':'");
                }
                ++m_At;
                if (value.m_Members.size() >= m_Limits.m_MaxMembers)
                {
                    return Fail("object exceeds " + std::to_string(m_Limits.m_MaxMembers) + " members");
                }
                value.m_Members.emplace_back(std::move(*key), Json{});
                auto child = Node(value.m_Members.back().second, depth + 1);
                if (!child)
                {
                    return std::unexpected(std::move(child.error()));
                }
                Space();
                if (m_At < m_Input.size() && m_Input[m_At] == ',')
                {
                    ++m_At;
                    continue;
                }
                if (m_At < m_Input.size() && m_Input[m_At] == '}')
                {
                    ++m_At;
                    return {};
                }
                return Fail("expected ',' or '}'");
            }
        }
        if (k_Ch == '[')
        {
            ++m_At;
            value.m_Kind = Json::Kind::Array;
            Space();
            if (m_At < m_Input.size() && m_Input[m_At] == ']')
            {
                ++m_At;
                return {};
            }
            while (true)
            {
                if (value.m_Items.size() >= m_Limits.m_MaxArray)
                {
                    return Fail("array exceeds " + std::to_string(m_Limits.m_MaxArray) + " elements");
                }
                value.m_Items.emplace_back();
                auto child = Node(value.m_Items.back(), depth + 1);
                if (!child)
                {
                    return std::unexpected(std::move(child.error()));
                }
                Space();
                if (m_At < m_Input.size() && m_Input[m_At] == ',')
                {
                    ++m_At;
                    continue;
                }
                if (m_At < m_Input.size() && m_Input[m_At] == ']')
                {
                    ++m_At;
                    return {};
                }
                return Fail("expected ',' or ']'");
            }
        }
        if (k_Ch == '"')
        {
            auto text = StringValue();
            if (!text)
            {
                return std::unexpected(std::move(text.error()));
            }
            value.m_Kind = Json::Kind::String;
            value.m_Text = std::move(*text);
            return {};
        }
        if (Literal("true"))
        {
            value.m_Kind = Json::Kind::Boolean;
            value.m_Boolean = true;
            return {};
        }
        if (Literal("false"))
        {
            value.m_Kind = Json::Kind::Boolean;
            return {};
        }
        if (Literal("null"))
        {
            return {};
        }
        return NumberValue(value);
    }

public:
    JsonParser(std::string_view input, const JsonLimits& limits) noexcept : m_Input(input), m_Limits(limits)
    {
    }

    [[nodiscard]]
    auto Run() noexcept -> ParseResult<Json>
    {
        const auto k_Validation = ValidateUtf8(m_Input);
        if (k_Validation.valid == 0)
        {
            m_At = k_Validation.error_offset;
            return Fail("JSON text is not valid UTF-8");
        }
        Json result;
        auto root = Node(result, 1);
        if (!root)
        {
            return std::unexpected(std::move(root.error()));
        }
        Space();
        if (m_At != m_Input.size())
        {
            return Fail("trailing data after JSON value");
        }
        return result;
    }
};

auto TryParseJson(std::string_view input, const JsonLimits& limits) noexcept -> JsonParseOutcome
{
    auto parsed = JsonParser(input, limits).Run();
    if (!parsed)
    {
        return {std::nullopt, std::move(parsed.error())};
    }
    return {std::move(*parsed), {}};
}

} // namespace Agni::Protocol
