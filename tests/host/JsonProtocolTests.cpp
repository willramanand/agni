#include "protocol/Json.hpp"

#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "support/json_escape/JsonEscape.hpp"

namespace
{

using Agni::Protocol::Json;
using Agni::Protocol::JsonLimits;
using Agni::Protocol::JsonParseOutcome;
using Agni::Protocol::TryParseJson;

void ReportError(std::string_view message) noexcept
{
    std::fprintf(stderr, "%.*s\n", static_cast<int>(message.size()), message.data());
}

auto Fail(std::string_view message) noexcept -> bool
{
    ReportError(message);
    return false;
}

auto Require(bool pass, std::string_view message) noexcept -> bool
{
    if (!pass)
    {
        return Fail(message);
    }
    return true;
}

auto RequireParsed(std::string_view input, const JsonLimits& limits = {}) noexcept -> std::optional<Json>
{
    auto outcome = TryParseJson(input, limits);
    if (!outcome.m_Value.has_value())
    {
        ReportError(outcome.m_Error);
        return std::nullopt;
    }
    return std::move(*outcome.m_Value);
}

auto RequireRejected(std::string_view input, std::string_view expected, const JsonLimits& limits = {}) noexcept -> bool
{
    const JsonParseOutcome k_Outcome = TryParseJson(input, limits);
    if (k_Outcome.m_Value.has_value())
    {
        return Fail("TryParseJson expected rejection: " + std::string(expected));
    }
    if (k_Outcome.m_Error != expected)
    {
        return Fail("TryParseJson unexpected diagnostic: got [" + k_Outcome.m_Error + "] expected [" +
                    std::string(expected) + "]");
    }
    return true;
}

auto CheckStrings() noexcept -> bool
{
    const std::string k_Raw("\0\b\f\n\r\t\"\\\x1f", 9);
    constexpr std::string_view k_Escaped = R"("\u0000\u0008\u000c\n\r\t\"\\\u001f")";
    if (!Require(Agni::Support::JsonString(k_Raw) == k_Escaped, "diagnostic escaping"))
    {
        return false;
    }
    if (!Require(Json::String(k_Raw).Dump() == k_Escaped, "message escaping"))
    {
        return false;
    }
    const auto k_Recovered = RequireParsed(k_Escaped);
    if (!k_Recovered || !Require(k_Recovered->Text() == k_Raw, "escaped byte recovery"))
    {
        return false;
    }
    for (int ch = 0; ch < 128; ++ch)
    {
        const std::string k_Value(1, static_cast<char>(ch));
        const auto k_Encoding = Agni::Support::JsonString(k_Value);
        if (!Require(k_Encoding == Json::String(k_Value).Dump(), "string encoding mismatch"))
        {
            return false;
        }
        const auto k_RoundTrip = RequireParsed(k_Encoding);
        if (!k_RoundTrip || !Require(k_RoundTrip->Text() == k_Value, "round trip"))
        {
            return false;
        }
    }
    const auto k_Pair = RequireParsed(R"("\ud83d\ude80")");
    const auto k_Low = RequireParsed(R"("\ud800\udc00")");
    const auto k_High = RequireParsed(R"("\udbff\udfff")");
    const auto k_Slash = RequireParsed(R"("\/")");
    return k_Pair && k_Low && k_High && k_Slash && Require(k_Pair->Text() == "\xf0\x9f\x9a\x80", "surrogate pair") &&
           Require(k_Low->Text() == "\xf0\x90\x80\x80", "surrogate lower bound") &&
           Require(k_High->Text() == "\xf4\x8f\xbf\xbf", "surrogate upper bound") &&
           Require(k_Slash->Text() == "/", "escaped slash");
}

auto CheckObjects() noexcept -> bool
{
    auto value = RequireParsed(R"({"id":1,"id":2,"n":-1.50e+3})");
    if (!value)
    {
        return false;
    }
    if (!Require(value->IntegerAt("id") == 1, "first occurrence lookup"))
    {
        return false;
    }
    if (!Require(!value->IntegerAt("n"), "fraction parsed as integer"))
    {
        return false;
    }
    value->Set("id", Json::Number(3));
    if (!Require(value->Dump() == R"({"id":3,"id":2,"n":-1.50e+3})", "lexemes, order and first occurrence replacement"))
    {
        return false;
    }
    const auto k_Min = RequireParsed("-9223372036854775808");
    const auto k_Max = RequireParsed("9223372036854775807");
    const auto k_Overflow = RequireParsed("9223372036854775808");
    const auto k_Underflow = RequireParsed("-9223372036854775809");
    const auto k_Spaced = RequireParsed("  42 \t\r\n");
    return k_Min && k_Max && k_Overflow && k_Underflow && k_Spaced &&
           Require(k_Min->Integer() == std::numeric_limits<int64_t>::min(), "signed lower bound") &&
           Require(k_Max->Integer() == std::numeric_limits<int64_t>::max(), "signed upper bound") &&
           Require(!k_Overflow->Integer(), "integer overflow") &&
           Require(!k_Underflow->Integer(), "integer underflow") &&
           Require(k_Spaced->Integer() == 42, "surrounding whitespace");
}

auto CheckLimits() noexcept -> bool
{
    JsonLimits limits;
    limits.m_MaxDepth = 2;
    limits.m_MaxArray = 2;
    limits.m_MaxNodes = 3;
    limits.m_MaxString = 2;
    limits.m_MaxMembers = 2;
    const auto k_Inclusive = RequireParsed(R"(["ab",1])", limits);
    if (!k_Inclusive || !Require(k_Inclusive->Dump() == R"(["ab",1])", "inclusive limits"))
    {
        return false;
    }
    if (!RequireRejected("[[1]]", "JSON nesting exceeds depth 2 at byte 2", limits) ||
        !RequireRejected(R"({"a":{"b":1}})", "JSON nesting exceeds depth 2 at byte 10", limits) ||
        !RequireRejected("[1,2,3]", "array exceeds 2 elements at byte 5", limits) ||
        !RequireRejected(R"({"a":1,"b":2,"c":3})", "object exceeds 2 members at byte 17", limits) ||
        !RequireRejected(R"("abc")", "string exceeds 2 bytes at byte 4", limits) ||
        !RequireRejected(R"({"abc":1})", "string exceeds 2 bytes at byte 5", limits) ||
        !RequireRejected("[]1", "trailing data after JSON value at byte 2", limits))
    {
        return false;
    }
    limits.m_MaxNodes = 2;
    if (!RequireRejected("[1,2]", "JSON value count exceeds 2 at byte 3", limits) ||
        !RequireRejected(R"({"a":1,"b":2})", "JSON value count exceeds 2 at byte 11", limits))
    {
        return false;
    }

    JsonLimits depthThree;
    depthThree.m_MaxDepth = 3;
    const auto k_DepthOk = RequireParsed("[[1]]", depthThree);
    if (!k_DepthOk || !Require(k_DepthOk->Dump() == "[[1]]", "exact depth limit"))
    {
        return false;
    }
    JsonLimits depthZero;
    depthZero.m_MaxDepth = 0;
    if (!RequireRejected("1", "JSON nesting exceeds depth 0 at byte 0", depthZero))
    {
        return false;
    }

    JsonLimits utf8StringLimit;
    utf8StringLimit.m_MaxString = 3;
    return RequireRejected(R"("\ud83d\ude80")", "string exceeds 3 bytes at byte 13", utf8StringLimit);
}

auto CheckTruncatedAndSyntax() noexcept -> bool
{
    return RequireRejected("", "unexpected end of JSON at byte 0") &&
           RequireRejected("   \t\r\n", "unexpected end of JSON at byte 6") &&
           RequireRejected("[", "unexpected end of JSON at byte 1") &&
           RequireRejected("[1", "expected ',' or ']' at byte 2") &&
           RequireRejected("[1,", "unexpected end of JSON at byte 3") &&
           RequireRejected("[1,]", "invalid number at byte 3") &&
           RequireRejected("[1 2]", "expected ',' or ']' at byte 3") &&
           RequireRejected("{", "expected object key at byte 1") &&
           RequireRejected(R"({"a")", "expected ':' at byte 4") &&
           RequireRejected(R"({"a" 1})", "expected ':' at byte 5") &&
           RequireRejected(R"({"a":)", "unexpected end of JSON at byte 5") &&
           RequireRejected(R"({"a":1)", "expected ',' or '}' at byte 6") &&
           RequireRejected(R"({"a":1,})", "expected object key at byte 7") &&
           RequireRejected(R"({"a":1 "b":2})", "expected ',' or '}' at byte 7") &&
           RequireRejected("{1:2}", "expected object key at byte 1") &&
           RequireRejected("tru", "invalid number at byte 0") && RequireRejected("fals", "invalid number at byte 0") &&
           RequireRejected("nul", "invalid number at byte 0") &&
           RequireRejected(R"("abc)", "unterminated string at byte 4") &&
           RequireRejected(R"("\)", "unterminated escape at byte 2") &&
           RequireRejected(R"("\u12)", "truncated unicode escape at byte 3") &&
           RequireRejected(R"("\ud83d)", "unpaired surrogate escape at byte 7") &&
           RequireRejected(R"("\ud83d\u)", "truncated unicode escape at byte 9") &&
           RequireRejected(R"("\ud83d\ud8)", "truncated unicode escape at byte 9") &&
           RequireRejected("true false", "trailing data after JSON value at byte 5") &&
           RequireRejected("null {}", "trailing data after JSON value at byte 5") &&
           RequireRejected("123 abc", "trailing data after JSON value at byte 4") &&
           RequireRejected(R"("a" "b")", "trailing data after JSON value at byte 4") &&
           RequireRejected("[] 1", "trailing data after JSON value at byte 3");
}

auto CheckEscapesAndUtf8() noexcept -> bool
{
    return RequireRejected(R"("\x")", "invalid escape at byte 3") &&
           RequireRejected(R"("\a")", "invalid escape at byte 3") &&
           RequireRejected(R"("\u123g")", "invalid unicode escape at byte 7") &&
           RequireRejected(R"("\u 123")", "invalid unicode escape at byte 4") &&
           RequireRejected(std::string("\"\x00\"", 3), "control character in string at byte 1") &&
           RequireRejected(std::string("\"\x01\"", 3), "control character in string at byte 1") &&
           RequireRejected(std::string("\"\x1f\"", 3), "control character in string at byte 1") &&
           RequireRejected(R"("\ud83d")", "unpaired surrogate escape at byte 7") &&
           RequireRejected(R"("\ud800x")", "unpaired surrogate escape at byte 7") &&
           RequireRejected(R"("\udbff\u0041")", "unpaired surrogate escape at byte 13") &&
           RequireRejected(R"("\ud83d\ud83d")", "unpaired surrogate escape at byte 13") &&
           RequireRejected(R"("\udc00")", "unpaired surrogate escape at byte 7") &&
           RequireRejected(R"("\udfff")", "unpaired surrogate escape at byte 7") &&
           RequireRejected("\xff", "JSON text is not valid UTF-8 at byte 0") &&
           RequireRejected("  \x80", "JSON text is not valid UTF-8 at byte 2") &&
           RequireRejected("\"\xc0\xaf\"", "JSON text is not valid UTF-8 at byte 1") &&
           RequireRejected("\"\xe0\x80\xaf\"", "JSON text is not valid UTF-8 at byte 1") &&
           RequireRejected("\"\xf4\x90\x80\x80\"", "JSON text is not valid UTF-8 at byte 1") &&
           RequireRejected("\xc2", "JSON text is not valid UTF-8 at byte 0");
}

auto CheckNumbers() noexcept -> bool
{
    if (!RequireRejected("01", "invalid number at byte 2") || !RequireRejected("-00", "invalid number at byte 3") ||
        !RequireRejected("-01", "invalid number at byte 3") || !RequireRejected(".5", "invalid number at byte 0") ||
        !RequireRejected("-.5", "invalid number at byte 1") || !RequireRejected("-", "invalid number at byte 1") ||
        !RequireRejected("1.", "invalid number at byte 2") || !RequireRejected("0.e1", "invalid number at byte 2") ||
        !RequireRejected("1e", "invalid number at byte 2") || !RequireRejected("1E", "invalid number at byte 2") ||
        !RequireRejected("1e+", "invalid number at byte 3") || !RequireRejected("1e-", "invalid number at byte 3") ||
        !RequireRejected("1.5e+", "invalid number at byte 5") || !RequireRejected("abc", "invalid number at byte 0") ||
        !RequireRejected("+1", "invalid number at byte 0") || !RequireRejected("NaN", "invalid number at byte 0") ||
        !RequireRejected("Infinity", "invalid number at byte 0"))
    {
        return false;
    }

    const std::string k_MaxLexeme(64, '1');
    const auto k_MaxNum = RequireParsed(k_MaxLexeme);
    return k_MaxNum && Require(k_MaxNum->IsNumber() && k_MaxNum->Text() == k_MaxLexeme, "64-byte number lexeme") &&
           Require(!k_MaxNum->Integer(), "64-byte number overflows int64") &&
           RequireRejected(std::string(65, '1'), "number lexeme exceeds 64 bytes at byte 65");
}

auto CheckTryParseJson() noexcept -> bool
{
    const JsonParseOutcome k_Ok = TryParseJson(R"({"ok":true,"items":[1,2]})");
    if (!k_Ok.m_Value.has_value())
    {
        return Fail("TryParseJson success outcome");
    }
    if (!Require(k_Ok.m_Error.empty(), "TryParseJson success outcome") ||
        !Require(k_Ok.m_Value->Dump() == R"({"ok":true,"items":[1,2]})", "TryParseJson parsed value"))
    {
        return false;
    }

    const JsonParseOutcome k_Bad = TryParseJson(R"({"bad":)");
    return Require(!k_Bad.m_Value.has_value(), "TryParseJson failure has no value") &&
           Require(k_Bad.m_Error == "unexpected end of JSON at byte 7", "TryParseJson failure message");
}

auto CheckRecovery() noexcept -> bool
{
    JsonLimits limits;
    limits.m_MaxDepth = 2;
    if (!RequireRejected("[[1]]", "JSON nesting exceeds depth 2 at byte 2", limits) ||
        !RequireRejected(R"({"bad":)", "unexpected end of JSON at byte 7", limits))
    {
        return false;
    }
    const auto k_Recovered = RequireParsed(R"({"ok":true,"n":42})", limits);
    return k_Recovered && Require(k_Recovered->Dump() == R"({"ok":true,"n":42})", "recovery after failures");
}

} // namespace

auto main() -> int
{
    if (!CheckStrings() || !CheckObjects() || !CheckLimits() || !CheckTruncatedAndSyntax() || !CheckEscapesAndUtf8() ||
        !CheckNumbers() || !CheckTryParseJson() || !CheckRecovery())
    {
        return 1;
    }
    return 0;
}
