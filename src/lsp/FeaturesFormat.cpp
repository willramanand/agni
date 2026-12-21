// textDocument/formatting and textDocument/rangeFormatting.
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "protocol/Json.hpp"

namespace Agni::lsp {
using Agni::Protocol::Json;
Json Server::Formatting(const Document& document) {
  auto result = Formatted(document);
  if (!result || *result == document.text) {
    return Json::Array();
  }
  const LineIndex lines(document.text);
  return Json::Array().Push(
      Json::Object()
          .Set("range", lines.Range({0, document.text.size()}, utf8_))
          .Set("newText", Json::String(*result)));
}
std::vector<std::string> Server::SplitLines(const std::string& text) {
  std::vector<std::string> result;
  size_t start = 0;
  while (start <= text.size()) {
    const auto end = text.find('\n', start);
    if (end == std::string::npos) {
      result.push_back(text.substr(start));
      break;
    }
    result.push_back(text.substr(start, end - start + 1));
    start = end + 1;
  }
  return result;
}
Json Server::RangeFormatting(const Document& document, const Json& params) {
  const auto* range = params.Get("range");
  if (!range) {
    return Json::Array();
  }
  auto result = Formatted(document);
  if (!result || *result == document.text) {
    return Json::Array();
  }
  // The whole document is formatted once; the edit is accepted only when every
  // changed line lies inside the requested range.
  const auto before = SplitLines(document.text), after = SplitLines(*result);
  size_t prefix = 0;
  while (prefix < before.size() && prefix < after.size() &&
         before[prefix] == after[prefix]) {
    ++prefix;
  }
  size_t suffix = 0;
  while (suffix < before.size() - prefix && suffix < after.size() - prefix &&
         before[before.size() - 1 - suffix] ==
             after[after.size() - 1 - suffix]) {
    ++suffix;
  }
  const LineIndex lines(document.text);
  const auto first = lines.Offset(range->Get("start"), utf8_);
  const auto last = lines.Offset(range->Get("end"), utf8_);
  size_t changed_start = 0;
  for (size_t i = 0; i < prefix; ++i) {
    changed_start += before[i].size();
  }
  size_t changed_end = document.text.size();
  for (size_t i = 0; i < suffix; ++i) {
    changed_end -= before[before.size() - 1 - i].size();
  }
  const auto allowed_end = [&](size_t offset) {
    const auto end = offset + LineRest(document.text, offset);
    return end < document.text.size() ? end + 1 : end;
  };
  if (!first || !last || changed_start < LineStart(document.text, *first) ||
      changed_end > allowed_end(*last)) {
    ShowMessage(
        3,
        "Agni range formatting would change lines outside the selection; "
        "use document formatting");
    return Json::Array();
  }
  std::string replacement;
  for (size_t i = prefix; i < after.size() - suffix; ++i) {
    replacement += after[i];
  }
  return Json::Array().Push(
      Json::Object()
          .Set("range", lines.Range({changed_start, changed_end}, utf8_))
          .Set("newText", Json::String(replacement)));
}
size_t Server::LineStart(const std::string& text, size_t offset) {
  while (offset > 0 && text[offset - 1] != '\n') {
    --offset;
  }
  return offset;
}
size_t Server::LineRest(const std::string& text, size_t offset) {
  const auto end = text.find('\n', offset);
  return (end == std::string::npos ? text.size() : end) - offset;
}
}  // namespace Agni::lsp
