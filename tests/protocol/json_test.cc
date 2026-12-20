#include "protocol/json.h"

#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "protocol/json_string.h"

namespace {
using crux::lsp::Json;
using crux::lsp::JsonError;
using crux::lsp::JsonLimits;
using crux::lsp::parse_json;

void Require(bool pass, const char* message) {
  if (!pass) throw std::runtime_error(message);
}

void CheckStrings() {
  const std::string raw("\0\b\f\n\r\t\"\\\x1f", 9);
  constexpr std::string_view kEscaped =
      R"("\u0000\u0008\u000c\n\r\t\"\\\u001f")";
  Require(crux::json_string(raw) == kEscaped, "diagnostic escaping");
  Require(Json::string(raw).dump() == kEscaped, "message escaping");
  Require(parse_json(kEscaped).text() == raw, "escaped byte recovery");
  for (int c = 0; c < 128; ++c) {
    const std::string value(1, static_cast<char>(c));
    const auto encoding = crux::json_string(value);
    Require(encoding == Json::string(value).dump(), "string encoding mismatch");
    Require(parse_json(encoding).text() == value, "round trip");
  }
  Require(parse_json(R"("\ud83d\ude80")").text() == "\xf0\x9f\x9a\x80",
          "surrogate pair");
}

void CheckObjects() {
  auto value = parse_json(R"({"id":1,"id":2,"n":-1.50e+3})");
  Require(value.integer_at("id") == 1, "first occurrence lookup");
  Require(!value.integer_at("n"), "fraction parsed as integer");
  value.set("id", Json::number(3));
  Require(value.dump() == R"({"id":3,"id":2,"n":-1.50e+3})",
          "lexemes, order and first occurrence replacement");
  Require(parse_json("-9223372036854775808").integer() ==
              std::numeric_limits<int64_t>::min(),
          "signed lower bound");
  Require(!parse_json("9223372036854775808").integer(), "integer overflow");
}

void CheckLimits() {
  JsonLimits limits;
  limits.max_depth = 2;
  limits.max_array = 2;
  limits.max_nodes = 3;
  limits.max_string = 2;
  limits.max_members = 2;
  Require(parse_json(R"(["ab",1])", limits).dump() == R"(["ab",1])",
          "inclusive limits");
  auto rejected = [&limits](std::string_view input, std::string_view reason) {
    try {
      parse_json(input, limits);
    } catch (const JsonError& e) {
      Require(std::string_view(e.what()).starts_with(reason),
              "wrong diagnostic");
      return;
    }
    throw std::runtime_error("expected rejection");
  };
  rejected("[[1]]", "JSON nesting");
  rejected("[1,2,3]", "array exceeds");
  rejected(R"({"a":1,"b":2,"c":3})", "object exceeds");
  rejected(R"("abc")", "string exceeds");
  rejected("[]1", "trailing data after JSON value at byte 2");
  limits.max_nodes = 2;
  rejected("[1,2]", "JSON value count");
}
}  // namespace

int main() {
  CheckStrings();
  CheckObjects();
  CheckLimits();
}
