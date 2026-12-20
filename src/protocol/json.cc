#include "protocol/json.h"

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
#include "utf8.h"

namespace crux::lsp {
Json Json::Boolean(bool value) {
  Json result;
  result.kind_ = kBoolean;
  result.boolean_ = value;
  return result;
}
Json Json::Number(int64_t value) {
  Json result;
  result.kind_ = kNumber;
  result.text_ = std::to_string(value);
  return result;
}
Json Json::String(std::string value) {
  Json result;
  result.kind_ = kString;
  result.text_ = std::move(value);
  return result;
}
Json Json::Array() {
  Json result;
  result.kind_ = kArray;
  return result;
}
Json Json::Object() {
  Json result;
  result.kind_ = kObject;
  return result;
}
std::optional<int64_t> Json::Integer() const {
  if (kind_ != kNumber) {
    return {};
  }
  int64_t value = 0;
  const auto* end = text_.data() + text_.size();
  auto [at, error] = std::from_chars(text_.data(), end, value);
  if (error != std::errc{} || at != end) {
    return {};
  }
  return value;
}
const Json* Json::Get(std::string_view key) const {
  if (kind_ != kObject) {
    return nullptr;
  }
  for (const auto& [name, value] : members_) {
    if (name == key) {
      return &value;
    }
  }
  return nullptr;
}
const std::string* Json::StringAt(std::string_view key) const {
  const auto* value = Get(key);
  return value && value->kind_ == kString ? &value->text_ : nullptr;
}
std::optional<int64_t> Json::IntegerAt(std::string_view key) const {
  const auto* value = Get(key);
  return value ? value->Integer() : std::nullopt;
}
Json& Json::Set(std::string key, Json value) {
  for (auto& [name, existing] : members_) {
    if (name == key) {
      existing = std::move(value);
      return *this;
    }
  }
  members_.emplace_back(std::move(key), std::move(value));
  return *this;
}
Json& Json::Push(Json value) {
  items_.push_back(std::move(value));
  return *this;
}

void Json::Dump(std::string& out) const {
  switch (kind_) {
    case kNull:
      out += "null";
      break;
    case kBoolean:
      out += boolean_ ? "true" : "false";
      break;
    case kNumber:
      out += text_;
      break;
    case kString:
      Agni::Support::AppendJsonString(out, text_);
      break;
    case kArray:
      out += '[';
      for (size_t i = 0; i < items_.size(); ++i) {
        if (i) {
          out += ',';
        }
        items_[i].Dump(out);
      }
      out += ']';
      break;
    case kObject:
      out += '{';
      for (size_t i = 0; i < members_.size(); ++i) {
        if (i) {
          out += ',';
        }
        Agni::Support::AppendJsonString(out, members_[i].first);
        out += ':';
        members_[i].second.Dump(out);
      }
      out += '}';
      break;
  }
}
std::string Json::Dump() const {
  std::string out;
  Dump(out);
  return out;
}

class JsonParser {
  template <typename Value>
  using ParseResult = std::expected<Value, std::string>;

  std::string_view input_;
  const JsonLimits& limits_;
  size_t at_ = 0, nodes_ = 0;

  [[nodiscard]] auto Fail(const std::string& message) const
      -> std::unexpected<std::string> {
    return std::unexpected(message + " at byte " + std::to_string(at_));
  }
  void Space() {
    while (at_ < input_.size() &&
           (input_[at_] == ' ' || input_[at_] == '\t' || input_[at_] == '\n' ||
            input_[at_] == '\r')) {
      ++at_;
    }
  }
  bool Literal(std::string_view word) {
    if (input_.substr(at_, word.size()) == word) {
      at_ += word.size();
      return true;
    }
    return false;
  }
  [[nodiscard]] ParseResult<uint32_t> Hex4() {
    if (at_ + 4 > input_.size()) {
      return Fail("truncated unicode escape");
    }
    uint32_t value = 0;
    for (size_t i = 0; i < 4; ++i) {
      const char c = input_[at_++];
      uint32_t digit = 0;
      if (c >= '0' && c <= '9') {
        digit = static_cast<uint32_t>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        digit = static_cast<uint32_t>(c - 'a' + 10);
      } else if (c >= 'A' && c <= 'F') {
        digit = static_cast<uint32_t>(c - 'A' + 10);
      } else {
        return Fail("invalid unicode escape");
      }
      value = value * 16 + digit;
    }
    return value;
  }
  [[nodiscard]] ParseResult<std::string> StringValue() {
    ++at_;  // opening quote
    std::string result;
    while (true) {
      if (at_ >= input_.size()) {
        return Fail("unterminated string");
      }
      const char c = input_[at_];
      if (c == '"') {
        ++at_;
        break;
      }
      if (static_cast<unsigned char>(c) < 0x20) {
        return Fail("control character in string");
      }
      if (c != '\\') {
        result += c;
        ++at_;
      } else {
        ++at_;
        if (at_ >= input_.size()) {
          return Fail("unterminated escape");
        }
        const char e = input_[at_++];
        switch (e) {
          case '"':
          case '\\':
          case '/':
            result += e;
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
          case 'u': {
            auto parsed_point = Hex4();
            if (!parsed_point) {
              return std::unexpected(std::move(parsed_point.error()));
            }
            uint32_t point = *parsed_point;
            if (point >= 0xd800 && point <= 0xdbff) {
              if (!Literal("\\u")) {
                return Fail("unpaired surrogate escape");
              }
              auto parsed_low = Hex4();
              if (!parsed_low) {
                return std::unexpected(std::move(parsed_low.error()));
              }
              const uint32_t low = *parsed_low;
              if (low < 0xdc00 || low > 0xdfff) {
                return Fail("unpaired surrogate escape");
              }
              point = 0x10000 + ((point - 0xd800) << 10U) + (low - 0xdc00);
            } else if (point >= 0xdc00 && point <= 0xdfff) {
              return Fail("unpaired surrogate escape");
            }
            std::array<unsigned char, 4> encoded{};
            const auto width = crux_utf8_encode(point, encoded.data());
            result.append(reinterpret_cast<const char*>(encoded.data()), width);
            break;
          }
          default:
            return Fail("invalid escape");
        }
      }
      if (result.size() > limits_.max_string) {
        return Fail("string exceeds " + std::to_string(limits_.max_string) +
                    " bytes");
      }
    }
    return result;
  }
  [[nodiscard]] ParseResult<void> NumberValue(Json& value) {
    const auto start = at_;
    if (at_ < input_.size() && input_[at_] == '-') {
      ++at_;
    }
    auto digits = [&] {
      const auto first = at_;
      while (at_ < input_.size() && input_[at_] >= '0' && input_[at_] <= '9') {
        ++at_;
      }
      return at_ - first;
    };
    const auto integral_start = at_;
    const auto integral = digits();
    if (integral == 0 || (integral > 1 && input_[integral_start] == '0')) {
      return Fail("invalid number");
    }
    if (at_ < input_.size() && input_[at_] == '.') {
      ++at_;
      if (digits() == 0) {
        return Fail("invalid number");
      }
    }
    if (at_ < input_.size() && (input_[at_] == 'e' || input_[at_] == 'E')) {
      ++at_;
      if (at_ < input_.size() && (input_[at_] == '+' || input_[at_] == '-')) {
        ++at_;
      }
      if (digits() == 0) {
        return Fail("invalid number");
      }
    }
    if (at_ - start > 64) {
      return Fail("number lexeme exceeds 64 bytes");
    }
    value.kind_ = Json::kNumber;
    value.text_ = std::string(input_.substr(start, at_ - start));
    return {};
  }
  [[nodiscard]] ParseResult<void> Node(Json& value, size_t depth) {
    if (++nodes_ > limits_.max_nodes) {
      return Fail("JSON value count exceeds " +
                  std::to_string(limits_.max_nodes));
    }
    if (depth > limits_.max_depth) {
      return Fail("JSON nesting exceeds depth " +
                  std::to_string(limits_.max_depth));
    }
    Space();
    if (at_ >= input_.size()) {
      return Fail("unexpected end of JSON");
    }
    const char c = input_[at_];
    if (c == '{') {
      ++at_;
      value.kind_ = Json::kObject;
      Space();
      if (at_ < input_.size() && input_[at_] == '}') {
        ++at_;
        return {};
      }
      while (true) {
        Space();
        if (at_ >= input_.size() || input_[at_] != '"') {
          return Fail("expected object key");
        }
        auto key = StringValue();
        if (!key) {
          return std::unexpected(std::move(key.error()));
        }
        Space();
        if (at_ >= input_.size() || input_[at_] != ':') {
          return Fail("expected ':'");
        }
        ++at_;
        if (value.members_.size() >= limits_.max_members) {
          return Fail("object exceeds " + std::to_string(limits_.max_members) +
                      " members");
        }
        value.members_.emplace_back(std::move(*key), Json{});
        auto child = Node(value.members_.back().second, depth + 1);
        if (!child) {
          return std::unexpected(std::move(child.error()));
        }
        Space();
        if (at_ < input_.size() && input_[at_] == ',') {
          ++at_;
          continue;
        }
        if (at_ < input_.size() && input_[at_] == '}') {
          ++at_;
          return {};
        }
        return Fail("expected ',' or '}'");
      }
    }
    if (c == '[') {
      ++at_;
      value.kind_ = Json::kArray;
      Space();
      if (at_ < input_.size() && input_[at_] == ']') {
        ++at_;
        return {};
      }
      while (true) {
        if (value.items_.size() >= limits_.max_array) {
          return Fail("array exceeds " + std::to_string(limits_.max_array) +
                      " elements");
        }
        value.items_.emplace_back();
        auto child = Node(value.items_.back(), depth + 1);
        if (!child) {
          return std::unexpected(std::move(child.error()));
        }
        Space();
        if (at_ < input_.size() && input_[at_] == ',') {
          ++at_;
          continue;
        }
        if (at_ < input_.size() && input_[at_] == ']') {
          ++at_;
          return {};
        }
        return Fail("expected ',' or ']'");
      }
    }
    if (c == '"') {
      auto text = StringValue();
      if (!text) {
        return std::unexpected(std::move(text.error()));
      }
      value.kind_ = Json::kString;
      value.text_ = std::move(*text);
      return {};
    }
    if (Literal("true")) {
      value.kind_ = Json::kBoolean;
      value.boolean_ = true;
      return {};
    }
    if (Literal("false")) {
      value.kind_ = Json::kBoolean;
      return {};
    }
    if (Literal("null")) {
      return {};
    }
    return NumberValue(value);
  }

 public:
  JsonParser(std::string_view input, const JsonLimits& limits)
      : input_(input), limits_(limits) {}
  [[nodiscard]] ParseResult<Json> Run() {
    const auto validation = crux_utf8_validate(
        reinterpret_cast<const unsigned char*>(input_.data()), input_.size());
    if (!validation.valid) {
      at_ = validation.error_offset;
      return Fail("JSON text is not valid UTF-8");
    }
    Json result;
    auto root = Node(result, 1);
    if (!root) {
      return std::unexpected(std::move(root.error()));
    }
    Space();
    if (at_ != input_.size()) {
      return Fail("trailing data after JSON value");
    }
    return result;
  }
};
JsonParseOutcome TryParseJson(std::string_view input,
                              const JsonLimits& limits) {
  auto parsed = JsonParser(input, limits).Run();
  if (!parsed) {
    return {std::nullopt, std::move(parsed.error())};
  }
  return {std::move(*parsed), {}};
}
Json ParseJson(std::string_view input, const JsonLimits& limits) {
  auto parsed = JsonParser(input, limits).Run();
  if (!parsed) {
    throw JsonError(parsed.error());
  }
  return std::move(*parsed);
}
}  // namespace crux::lsp
