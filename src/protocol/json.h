#ifndef AGNI_SRC_PROTOCOL_JSON_H_
#define AGNI_SRC_PROTOCOL_JSON_H_

// Small bounded JSON value, parser and serializer for editor and tool messages.
// Every limit is enforced while parsing untrusted client input.
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crux::lsp {
struct JsonLimits {
  size_t max_depth = 64;
  size_t max_string = size_t{8} * 1024 * 1024;
  size_t max_array = 100000;
  size_t max_members = 4096;
  size_t max_nodes = 1000000;
};
struct JsonError : std::runtime_error {
  using std::runtime_error::runtime_error;
};
class Json {
 public:
  enum Kind { kNull, kBoolean, kNumber, kString, kArray, kObject };

  Json() = default;
  static Json Boolean(bool value);
  static Json Number(int64_t value);
  static Json String(std::string value);
  static Json Array();
  static Json Object();

  Kind GetKind() const { return kind_; }
  bool IsNull() const { return kind_ == kNull; }
  bool IsString() const { return kind_ == kString; }
  bool IsObject() const { return kind_ == kObject; }
  bool IsArray() const { return kind_ == kArray; }
  bool IsNumber() const { return kind_ == kNumber; }
  bool IsBoolean() const { return kind_ == kBoolean; }
  bool AsBoolean() const { return kind_ == kBoolean && boolean_; }
  // String payload, or the exact lexeme of a number.
  const std::string& Text() const { return text_; }
  std::optional<int64_t> Integer() const;
  const std::vector<Json>& Items() const { return items_; }
  const std::vector<std::pair<std::string, Json>>& Members() const {
    return members_;
  }
  const Json* Get(std::string_view key) const;
  const std::string* StringAt(std::string_view key) const;
  std::optional<int64_t> IntegerAt(std::string_view key) const;

  Json& Set(std::string key, Json value);
  Json& Push(Json value);
  std::string Dump() const;
  void Dump(std::string& out) const;

 private:
  friend class JsonParser;
  Kind kind_ = kNull;
  bool boolean_ = false;
  std::string text_;
  std::vector<Json> items_;
  std::vector<std::pair<std::string, Json>> members_;
};
struct JsonParseOutcome {
  std::optional<Json> value;
  std::string error;
};
JsonParseOutcome TryParseJson(std::string_view input,
                              const JsonLimits& limits = {});
Json ParseJson(std::string_view input, const JsonLimits& limits = {});
}  // namespace crux::lsp

#endif  // AGNI_SRC_PROTOCOL_JSON_H_
