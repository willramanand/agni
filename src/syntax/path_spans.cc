#include "syntax/path_spans.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

#include "source/span.h"

namespace crux {
namespace {
bool identifier_start(char c) {
  const auto byte = static_cast<unsigned char>(c);
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
         byte >= 0x80;
}
bool identifier_part(char c) {
  return identifier_start(c) || (c >= '0' && c <= '9');
}
size_t identifier_end(const std::string& text, size_t at, size_t end) {
  while (at < end && identifier_part(text[at])) {
    ++at;
  }
  return at;
}
}  // namespace

size_t SkipPathTrivia(const std::string& text, size_t at, size_t end) {
  while (at < end) {
    const char c = text[at];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      ++at;
    } else if (c == '/' && at + 1 < end && text[at + 1] == '/') {
      while (at < end && text[at] != '\n') {
        ++at;
      }
    } else if (c == '/' && at + 1 < end && text[at + 1] == '*') {
      at += 2;
      while (at + 1 < end && !(text[at] == '*' && text[at + 1] == '/')) {
        ++at;
      }
      at = std::min(end, at + 2);
    } else {
      break;
    }
  }
  return at;
}

std::vector<Span> path_spans(const std::string& text, size_t start,
                             size_t end) {
  std::vector<Span> result;
  end = std::min(end, text.size());
  auto at = SkipPathTrivia(text, start, end);
  if (at < end && text[at] == '.') {
    at = SkipPathTrivia(text, at + 1, end);
  }
  while (at < end && identifier_start(text[at])) {
    const auto finish = identifier_end(text, at, end);
    result.push_back({at, finish});
    at = SkipPathTrivia(text, finish, end);
    if (at + 1 < end && text[at] == ':' && text[at + 1] == ':') {
      at = SkipPathTrivia(text, at + 2, end);
    } else if (at < end && text[at] == '.' &&
               (at + 1 >= end || text[at + 1] != '.')) {
      at = SkipPathTrivia(text, at + 1, end);
    } else {
      break;
    }
  }
  return result;
}
std::vector<Span> keyword_path(const std::string& text, Span within,
                               const std::string& keyword) {
  const auto keyword_at = identifier_span(text, within, keyword);
  if (keyword_at.end == 0) {
    return {};
  }
  return path_spans(text, keyword_at.end, within.end);
}
std::vector<Span> module_declaration_path(const std::string& text) {
  // Match lex() at the start of a UTF-8 file, including the original byte
  // offsets.
  const auto first = SkipPathTrivia(
      text, text.starts_with("\xef\xbb\xbf") ? 3 : 0, text.size());
  const auto keyword_at = identifier_span(text, {first, text.size()}, "module");
  if (keyword_at.end == 0 || keyword_at.start != first) {
    return {};
  }
  return path_spans(text, keyword_at.end, text.size());
}
Span identifier_span(const std::string& text, Span within,
                     const std::string& name) {
  const auto end = std::min(within.end, text.size());
  auto at = within.start;
  while (at < end) {
    at = SkipPathTrivia(text, at, end);
    if (at >= end) {
      break;
    }
    const char c = text[at];
    if (c == '"') {
      ++at;
      while (at < end && text[at] != '"') {
        at += text[at] == '\\' ? 2 : 1;
      }
      ++at;
    } else if (identifier_start(c)) {
      const auto finish = identifier_end(text, at, end);
      if (text.compare(at, finish - at, name) == 0 &&
          finish - at == name.size()) {
        return {at, finish};
      }
      at = finish;
    } else if (c >= '0' && c <= '9') {
      at = identifier_end(text, at, end);
    } else {
      ++at;
    }
  }
  return {};
}
Span identifier_before(const std::string& text, size_t before, char separator) {
  auto at = std::min(before, text.size());
  auto back = [&] {
    while (at > 0 && (text[at - 1] == ' ' || text[at - 1] == '\t' ||
                      text[at - 1] == '\r' || text[at - 1] == '\n')) {
      --at;
    }
  };
  back();
  if (at == 0 || text[at - 1] != separator) {
    return {};
  }
  --at;
  back();
  const auto finish = at;
  while (at > 0 && identifier_part(text[at - 1])) {
    --at;
  }
  if (at == finish || !identifier_start(text[at])) {
    return {};
  }
  return {at, finish};
}
Span member_after(const std::string& text, size_t after) {
  auto at = SkipPathTrivia(text, after, text.size());
  if (at >= text.size() || text[at] != '.') {
    return {};
  }
  at = SkipPathTrivia(text, at + 1, text.size());
  if (at >= text.size() || !identifier_start(text[at])) {
    return {};
  }
  return {at, identifier_end(text, at, text.size())};
}

}  // namespace crux
