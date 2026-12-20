#include "protocol/json.h"

#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "support/json_escape/JsonEscape.hpp"

namespace {
using crux::lsp::Json;
using crux::lsp::JsonError;
using crux::lsp::JsonLimits;
using crux::lsp::JsonParseOutcome;
using crux::lsp::ParseJson;
using crux::lsp::TryParseJson;

void Require(bool pass, const char* message) {
  if (!pass) throw std::runtime_error(message);
}

void RequireRejected(std::string_view input, std::string_view expected,
                     const JsonLimits& limits = {}) {
  const JsonParseOutcome outcome = TryParseJson(input, limits);
  if (outcome.value.has_value()) {
    throw std::runtime_error("TryParseJson expected rejection: " +
                             std::string(expected));
  }
  if (outcome.error != expected) {
    throw std::runtime_error("TryParseJson unexpected diagnostic: got [" +
                             outcome.error + "] expected [" +
                             std::string(expected) + "]");
  }
  try {
    (void)ParseJson(input, limits);
  } catch (const JsonError& e) {
    if (std::string_view(e.what()) != expected) {
      throw std::runtime_error("unexpected diagnostic: got [" +
                               std::string(e.what()) + "] expected [" +
                               std::string(expected) + "]");
    }
    return;
  }
  throw std::runtime_error("expected rejection: " + std::string(expected));
}

void CheckStrings() {
  const std::string raw("\0\b\f\n\r\t\"\\\x1f", 9);
  constexpr std::string_view kEscaped =
      R"("\u0000\u0008\u000c\n\r\t\"\\\u001f")";
  Require(Agni::Support::JsonString(raw) == kEscaped, "diagnostic escaping");
  Require(Json::String(raw).Dump() == kEscaped, "message escaping");
  Require(ParseJson(kEscaped).Text() == raw, "escaped byte recovery");
  for (int c = 0; c < 128; ++c) {
    const std::string value(1, static_cast<char>(c));
    const auto encoding = Agni::Support::JsonString(value);
    Require(encoding == Json::String(value).Dump(), "string encoding mismatch");
    Require(ParseJson(encoding).Text() == value, "round trip");
  }
  Require(ParseJson(R"("\ud83d\ude80")").Text() == "\xf0\x9f\x9a\x80",
          "surrogate pair");
  Require(ParseJson(R"("\ud800\udc00")").Text() == "\xf0\x90\x80\x80",
          "surrogate lower bound");
  Require(ParseJson(R"("\udbff\udfff")").Text() == "\xf4\x8f\xbf\xbf",
          "surrogate upper bound");
  Require(ParseJson(R"("\/")").Text() == "/", "escaped slash");
}

void CheckObjects() {
  auto value = ParseJson(R"({"id":1,"id":2,"n":-1.50e+3})");
  Require(value.IntegerAt("id") == 1, "first occurrence lookup");
  Require(!value.IntegerAt("n"), "fraction parsed as integer");
  value.Set("id", Json::Number(3));
  Require(value.Dump() == R"({"id":3,"id":2,"n":-1.50e+3})",
          "lexemes, order and first occurrence replacement");
  Require(ParseJson("-9223372036854775808").Integer() ==
              std::numeric_limits<int64_t>::min(),
          "signed lower bound");
  Require(ParseJson("9223372036854775807").Integer() ==
              std::numeric_limits<int64_t>::max(),
          "signed upper bound");
  Require(!ParseJson("9223372036854775808").Integer(), "integer overflow");
  Require(!ParseJson("-9223372036854775809").Integer(), "integer underflow");
  Require(ParseJson("  42 \t\r\n").Integer() == 42, "surrounding whitespace");
}

void CheckLimits() {
  JsonLimits limits;
  limits.max_depth = 2;
  limits.max_array = 2;
  limits.max_nodes = 3;
  limits.max_string = 2;
  limits.max_members = 2;
  Require(ParseJson(R"(["ab",1])", limits).Dump() == R"(["ab",1])",
          "inclusive limits");
  RequireRejected("[[1]]", "JSON nesting exceeds depth 2 at byte 2", limits);
  RequireRejected(R"({"a":{"b":1}})", "JSON nesting exceeds depth 2 at byte 10",
                  limits);
  RequireRejected("[1,2,3]", "array exceeds 2 elements at byte 5", limits);
  RequireRejected(R"({"a":1,"b":2,"c":3})",
                  "object exceeds 2 members at byte 17", limits);
  RequireRejected(R"("abc")", "string exceeds 2 bytes at byte 4", limits);
  RequireRejected(R"({"abc":1})", "string exceeds 2 bytes at byte 5", limits);
  RequireRejected("[]1", "trailing data after JSON value at byte 2", limits);
  limits.max_nodes = 2;
  RequireRejected("[1,2]", "JSON value count exceeds 2 at byte 3", limits);
  RequireRejected(R"({"a":1,"b":2})", "JSON value count exceeds 2 at byte 11",
                  limits);

  JsonLimits depth_three;
  depth_three.max_depth = 3;
  Require(ParseJson("[[1]]", depth_three).Dump() == "[[1]]",
          "exact depth limit");
  JsonLimits depth_zero;
  depth_zero.max_depth = 0;
  RequireRejected("1", "JSON nesting exceeds depth 0 at byte 0", depth_zero);

  JsonLimits utf8_string_limit;
  utf8_string_limit.max_string = 3;
  RequireRejected(R"("\ud83d\ude80")", "string exceeds 3 bytes at byte 13",
                  utf8_string_limit);
}

void CheckTruncatedAndSyntax() {
  RequireRejected("", "unexpected end of JSON at byte 0");
  RequireRejected("   \t\r\n", "unexpected end of JSON at byte 6");
  RequireRejected("[", "unexpected end of JSON at byte 1");
  RequireRejected("[1", "expected ',' or ']' at byte 2");
  RequireRejected("[1,", "unexpected end of JSON at byte 3");
  RequireRejected("[1,]", "invalid number at byte 3");
  RequireRejected("[1 2]", "expected ',' or ']' at byte 3");
  RequireRejected("{", "expected object key at byte 1");
  RequireRejected(R"({"a")", "expected ':' at byte 4");
  RequireRejected(R"({"a" 1})", "expected ':' at byte 5");
  RequireRejected(R"({"a":)", "unexpected end of JSON at byte 5");
  RequireRejected(R"({"a":1)", "expected ',' or '}' at byte 6");
  RequireRejected(R"({"a":1,})", "expected object key at byte 7");
  RequireRejected(R"({"a":1 "b":2})", "expected ',' or '}' at byte 7");
  RequireRejected("{1:2}", "expected object key at byte 1");
  RequireRejected("tru", "invalid number at byte 0");
  RequireRejected("fals", "invalid number at byte 0");
  RequireRejected("nul", "invalid number at byte 0");
  RequireRejected(R"("abc)", "unterminated string at byte 4");
  RequireRejected(R"("\)", "unterminated escape at byte 2");
  RequireRejected(R"("\u12)", "truncated unicode escape at byte 3");
  RequireRejected(R"("\ud83d)", "unpaired surrogate escape at byte 7");
  RequireRejected(R"("\ud83d\u)", "truncated unicode escape at byte 9");
  RequireRejected(R"("\ud83d\ud8)", "truncated unicode escape at byte 9");
  RequireRejected("true false", "trailing data after JSON value at byte 5");
  RequireRejected("null {}", "trailing data after JSON value at byte 5");
  RequireRejected("123 abc", "trailing data after JSON value at byte 4");
  RequireRejected(R"("a" "b")", "trailing data after JSON value at byte 4");
  RequireRejected("[] 1", "trailing data after JSON value at byte 3");
}

void CheckEscapesAndUtf8() {
  RequireRejected(R"("\x")", "invalid escape at byte 3");
  RequireRejected(R"("\a")", "invalid escape at byte 3");
  RequireRejected(R"("\u123g")", "invalid unicode escape at byte 7");
  RequireRejected(R"("\u 123")", "invalid unicode escape at byte 4");
  RequireRejected(std::string("\"\x00\"", 3),
                  "control character in string at byte 1");
  RequireRejected(std::string("\"\x01\"", 3),
                  "control character in string at byte 1");
  RequireRejected(std::string("\"\x1f\"", 3),
                  "control character in string at byte 1");
  RequireRejected(R"("\ud83d")", "unpaired surrogate escape at byte 7");
  RequireRejected(R"("\ud800x")", "unpaired surrogate escape at byte 7");
  RequireRejected(R"("\udbff\u0041")", "unpaired surrogate escape at byte 13");
  RequireRejected(R"("\ud83d\ud83d")", "unpaired surrogate escape at byte 13");
  RequireRejected(R"("\udc00")", "unpaired surrogate escape at byte 7");
  RequireRejected(R"("\udfff")", "unpaired surrogate escape at byte 7");
  RequireRejected("\xff", "JSON text is not valid UTF-8 at byte 0");
  RequireRejected("  \x80", "JSON text is not valid UTF-8 at byte 2");
  RequireRejected("\"\xc0\xaf\"", "JSON text is not valid UTF-8 at byte 1");
  RequireRejected("\"\xe0\x80\xaf\"", "JSON text is not valid UTF-8 at byte 1");
  RequireRejected("\"\xf4\x90\x80\x80\"",
                  "JSON text is not valid UTF-8 at byte 1");
  RequireRejected("\xc2", "JSON text is not valid UTF-8 at byte 0");
}

void CheckNumbers() {
  RequireRejected("01", "invalid number at byte 2");
  RequireRejected("-00", "invalid number at byte 3");
  RequireRejected("-01", "invalid number at byte 3");
  RequireRejected(".5", "invalid number at byte 0");
  RequireRejected("-.5", "invalid number at byte 1");
  RequireRejected("-", "invalid number at byte 1");
  RequireRejected("1.", "invalid number at byte 2");
  RequireRejected("0.e1", "invalid number at byte 2");
  RequireRejected("1e", "invalid number at byte 2");
  RequireRejected("1E", "invalid number at byte 2");
  RequireRejected("1e+", "invalid number at byte 3");
  RequireRejected("1e-", "invalid number at byte 3");
  RequireRejected("1.5e+", "invalid number at byte 5");
  RequireRejected("abc", "invalid number at byte 0");
  RequireRejected("+1", "invalid number at byte 0");
  RequireRejected("NaN", "invalid number at byte 0");
  RequireRejected("Infinity", "invalid number at byte 0");

  const std::string max_lexeme(64, '1');
  auto max_num = ParseJson(max_lexeme);
  Require(max_num.IsNumber() && max_num.Text() == max_lexeme,
          "64-byte number lexeme");
  Require(!max_num.Integer(), "64-byte number overflows int64");
  RequireRejected(std::string(65, '1'),
                  "number lexeme exceeds 64 bytes at byte 65");
}

void CheckTryParseJson() {
  const JsonParseOutcome ok = TryParseJson(R"({"ok":true,"items":[1,2]})");
  Require(ok.value.has_value() && ok.error.empty(),
          "TryParseJson success outcome");
  Require(ok.value->Dump() == R"({"ok":true,"items":[1,2]})",
          "TryParseJson parsed value");

  const JsonParseOutcome bad = TryParseJson(R"({"bad":)");
  Require(!bad.value.has_value(), "TryParseJson failure has no value");
  Require(bad.error == "unexpected end of JSON at byte 7",
          "TryParseJson failure message");
}

void CheckRecovery() {
  JsonLimits limits;
  limits.max_depth = 2;
  RequireRejected("[[1]]", "JSON nesting exceeds depth 2 at byte 2", limits);
  RequireRejected(R"({"bad":)", "unexpected end of JSON at byte 7", limits);
  Require(ParseJson(R"({"ok":true,"n":42})", limits).Dump() ==
              R"({"ok":true,"n":42})",
          "recovery after failures");
}
}  // namespace

int main() {
  try {
    CheckStrings();
    CheckObjects();
    CheckLimits();
    CheckTruncatedAndSyntax();
    CheckEscapesAndUtf8();
    CheckNumbers();
    CheckTryParseJson();
    CheckRecovery();
  } catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
  }
}
