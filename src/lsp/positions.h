#ifndef AGNI_SRC_LSP_POSITIONS_H_
#define AGNI_SRC_LSP_POSITIONS_H_

// Text positions (compiler spans are UTF-8 bytes; LSP positions use the
// negotiated encoding), paths and URIs.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "protocol/Json.hpp"
#include "source/Span.hpp"

namespace Agni::lsp {
namespace fs = std::filesystem;
size_t SequenceLength(unsigned char lead);
class LineIndex {
  const std::string& text_;
  std::vector<size_t> starts_{0};

 public:
  explicit LineIndex(const std::string& source) : text_(source) {
    for (size_t i = 0; i < text_.size(); ++i) {
      if (text_[i] == '\r') {
        if (i + 1 < text_.size() && text_[i + 1] == '\n') {
          ++i;
        }
        starts_.push_back(i + 1);
      } else if (text_[i] == '\n') {
        starts_.push_back(i + 1);
      }
    }
  }
  size_t LineOf(size_t byte) const {
    return static_cast<size_t>(
        std::upper_bound(starts_.begin(), starts_.end(), byte) -
        starts_.begin() - 1);
  }
  size_t LineStart(size_t line) const { return starts_[line]; }
  size_t ContentEnd(size_t line) const {
    auto end = line + 1 < starts_.size() ? starts_[line + 1] : text_.size();
    if (end > starts_[line] && text_[end - 1] == '\n') {
      --end;
    }
    if (end > starts_[line] && text_[end - 1] == '\r') {
      --end;
    }
    return end;
  }
  Agni::Protocol::Json Position(size_t byte, bool utf8) const {
    byte = std::min(byte, text_.size());
    const auto line = static_cast<size_t>(
        std::upper_bound(starts_.begin(), starts_.end(), byte) -
        starts_.begin() - 1);
    const auto end = std::min(byte, ContentEnd(line));
    size_t units = 0;
    for (size_t at = starts_[line]; at < end;) {
      const auto width = SequenceLength(static_cast<unsigned char>(text_[at]));
      units += utf8 ? width : (width == 4 ? 2 : 1);
      at += width;
    }
    return Agni::Protocol::Json::Object()
        .Set("line", Agni::Protocol::Json::Number(static_cast<int64_t>(line)))
        .Set("character",
             Agni::Protocol::Json::Number(static_cast<int64_t>(units)));
  }
  Agni::Protocol::Json Range(Span span, bool utf8) const {
    return Agni::Protocol::Json::Object()
        .Set("start", Position(span.m_Start, utf8))
        .Set("end", Position(std::max(span.m_Start, span.m_End), utf8));
  }
  // Clamps past-the-end lines/characters and rounds positions inside a scalar
  // down.
  size_t Offset(int64_t line, int64_t character, bool utf8) const {
    if (line < 0) {
      return 0;
    }
    if (static_cast<uint64_t>(line) >= starts_.size()) {
      return text_.size();
    }
    const auto row = static_cast<size_t>(line);
    auto at = starts_[row];
    const auto end = ContentEnd(row);
    int64_t units = 0;
    while (at < end) {
      const auto width = SequenceLength(static_cast<unsigned char>(text_[at]));
      const int64_t step =
          utf8 ? static_cast<int64_t>(width) : (width == 4 ? 2 : 1);
      if (units + step > character) {
        break;
      }
      units += step;
      at += width;
    }
    return at;
  }
  std::optional<size_t> Offset(const Agni::Protocol::Json* position,
                               bool utf8) const {
    if (!position || !position->IsObject()) {
      return {};
    }
    const auto line = position->IntegerAt("line");
    const auto character = position->IntegerAt("character");
    if (!line || !character) {
      return {};
    }
    return Offset(*line, *character, utf8);
  }
};
std::string LowerAscii(std::string text);
std::string FromU8(const std::u8string& text);
// Converts `path` to its narrow native string without throwing (Windows code
// page failures return an error message).
std::expected<std::string, std::string> TryPathString(const fs::path& path);
// Display name for syntax-only work (symbols, formatting); never used to locate
// files.
std::string DisplayPath(const fs::path& path);
std::string PathKey(const fs::path& path);
std::optional<fs::path> UriPath(const std::string& uri);
std::string PathUri(const fs::path& path);
}  // namespace Agni::lsp

#endif  // AGNI_SRC_LSP_POSITIONS_H_
