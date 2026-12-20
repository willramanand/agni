#include "lint/SourceIndex.hpp"

#include <algorithm>
#include <cctype>

#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Token.hpp"

namespace Agni {
namespace {

size_t skip_quoted_literal(std::string_view text, size_t pos, char quote) {
  const size_t n = text.size();
  ++pos;
  while (pos < n) {
    if (text[pos] == '\\' && pos + 1 < n) {
      pos += 2;
      continue;
    }
    if (text[pos] == quote) {
      return pos + 1;
    }
    ++pos;
  }
  return n;
}

// Reuse the parser's bounded interpolation scanner. Literal text and format
// specifiers cannot reference an item, but expressions inside holes can.
size_t index_interpolation(Source& source, SourceIndex& index, size_t start) {
  const auto holes = InterpolationHoles(source, start);
  for (const auto& hole : holes) {
    for (const auto& token :
         LexInterpolationHole(source, hole.m_Open + 1, hole.m_Split)) {
      if (token.m_Kind == Token::Kind::Word) {
        index.code_words[text_of(source, token.m_Span)].push_back(token.m_Span);
      } else if (token.m_Kind == Token::Kind::Text && token.m_Text.starts_with('$')) {
        index_interpolation(source, index, token.m_Span.m_Start);
      }
    }
  }
  return holes.empty() ? start + 2 : holes.back().m_Close + 1;
}

bool only_ws_or_statement_delim(std::string_view slice) {
  for (const char c : slice) {
    if (c != ' ' && c != '\t' && c != '\r' && c != ';' && c != ',' &&
        c != ')' && c != '}') {
      return false;
    }
  }
  return true;
}

bool contains_word_prefix(std::string_view lower_text,
                          std::string_view needle) {
  if (needle.empty()) {
    return false;
  }
  size_t pos = 0;
  while ((pos = lower_text.find(needle, pos)) != std::string_view::npos) {
    if (pos == 0 || !word_byte(lower_text[pos - 1])) {
      return true;
    }
    ++pos;
  }
  return false;
}

}  // namespace

bool word_byte(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

char lower_ascii(char c) {
  return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

std::string to_lower_ascii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    out.push_back(lower_ascii(c));
  }
  return out;
}

std::string_view text_of(const Source& source, Span span) {
  if (span.m_End > source.m_Text.size() || span.m_Start >= span.m_End) {
    return {};
  }
  return std::string_view{source.m_Text}.substr(span.m_Start,
                                              span.m_End - span.m_Start);
}

void scan_source(Source& source, SourceIndex& index) {
  const std::string_view text = source.m_Text;
  const size_t n = text.size();
  size_t i = 0;
  while (i < n) {
    if (text[i] == '/' && i + 1 < n && text[i + 1] == '/') {
      const size_t start = i;
      i += 2;
      while (i < n && text[i] != '\n') {
        ++i;
      }
      index.comments.push_back({start, i});
      continue;
    }
    if (text[i] == '/' && i + 1 < n && text[i + 1] == '*') {
      const size_t start = i;
      i += 2;
      while (i + 1 < n && !(text[i] == '*' && text[i + 1] == '/')) {
        ++i;
      }
      i = (i + 1 < n) ? i + 2 : n;
      index.comments.push_back({start, i});
      continue;
    }
    // Raw strings may contain entire comment lines. For interpolations, start
    // the closing-quote search after the last hole, whose expression can itself
    // quote text.
    if (text[i] == '"' || text.substr(i, 2) == "$\"") {
      const size_t opener = i + (text[i] == '$' ? 1u : 0u);
      const size_t after =
          opener == i ? opener + 1 : index_interpolation(source, index, i);
      if (text.substr(opener, 3) == "\"\"\"") {
        size_t end = opener + 3;
        while (end < n && text[end] == '"') {
          ++end;
        }
        const auto quotes = text.substr(opener, end - opener);
        const auto closing = text.find(quotes, std::max(after, end));
        i = closing == std::string_view::npos ? n : closing + quotes.size();
      } else {
        i = skip_quoted_literal(text, after - 1, '"');
      }
      continue;
    }
    if (text[i] == '\'') {
      i = skip_quoted_literal(text, i, text[i]);
      continue;
    }
    if (word_byte(text[i]) &&
        std::isdigit(static_cast<unsigned char>(text[i])) == 0) {
      const size_t start = i;
      while (i < n && word_byte(text[i])) {
        ++i;
      }
      index.code_words[text.substr(start, i - start)].push_back({start, i});
      continue;
    }
    ++i;
  }
}

size_t line_start_of(std::string_view text, size_t offset) {
  if (offset > text.size()) {
    offset = text.size();
  }
  if (offset == 0) {
    return 0;
  }
  const size_t nl = text.rfind('\n', offset - 1);
  return nl == std::string_view::npos ? 0 : nl + 1;
}

size_t line_end_of(std::string_view text, size_t offset) {
  if (offset >= text.size()) {
    return text.size();
  }
  const size_t nl = text.find('\n', offset);
  return nl == std::string_view::npos ? text.size() : nl;
}

bool line_is_blank(std::string_view line) {
  for (const char c : line) {
    if (c != ' ' && c != '\t' && c != '\r') {
      return false;
    }
  }
  return true;
}

std::string_view strip_space(std::string_view text) {
  const size_t begin = text.find_first_not_of(" \t\r");
  if (begin == std::string_view::npos) {
    return {};
  }
  return text.substr(begin, text.find_last_not_of(" \t\r") - begin + 1);
}

void collect_comments_overlapping(const SourceIndex& index, Span range,
                                  std::vector<Span>& out) {
  if (range.m_Start >= range.m_End) {
    return;
  }
  for (const auto& c : index.comments) {
    if (c.m_End <= range.m_Start) {
      continue;
    }
    if (c.m_Start >= range.m_End) {
      break;
    }
    out.push_back(c);
  }
}

bool is_lint_directive(std::string_view comment) {
  return comment.starts_with("//") &&
         strip_space(comment.substr(2)).starts_with("agni:allow");
}

bool comment_allows(std::string_view raw_comment, std::string_view lower_code,
                    std::string_view rule_name,
                    std::initializer_list<std::string_view> extra_keywords) {
  const std::string lower = to_lower_ascii(raw_comment);
  const std::string allow_code = "allow(" + std::string(lower_code) + ")";
  const std::string allow_rule = "allow(" + std::string(rule_name) + ")";
  if (lower.find(allow_code) != std::string::npos ||
      lower.find(allow_rule) != std::string::npos ||
      lower.find("allow(all)") != std::string::npos ||
      contains_word_prefix(lower, "nolint") ||
      lower.find("lint:ignore") != std::string::npos ||
      lower.find("agni:allow") != std::string::npos ||
      lower.find("crux:allow") != std::string::npos) {
    return true;
  }
  static constexpr std::string_view kGeneralMarkers[] = {
      "intentional", "deliberate", "by design", "on purpose", "expected",
  };
  for (const auto marker : kGeneralMarkers) {
    if (contains_word_prefix(lower, marker)) {
      return true;
    }
  }
  for (const auto kw : extra_keywords) {
    if (contains_word_prefix(lower, kw)) {
      return true;
    }
  }
  return false;
}

bool has_intentional_comment(
    const Source& source, const SourceIndex& index, Span target,
    std::string_view code, std::string_view rule_name,
    std::initializer_list<std::string_view> extra_keywords, Span doc_span,
    CommentScope scope) {
  const bool outer_only = scope == CommentScope::Outer;
  const bool arm_only = scope == CommentScope::Arm;
  const std::string_view text = source.m_Text;
  const std::string lower_code = to_lower_ascii(code);
  if (doc_span.m_End <= text.size() && doc_span.m_Start < doc_span.m_End) {
    if (comment_allows(
            text.substr(doc_span.m_Start, doc_span.m_End - doc_span.m_Start),
            lower_code, rule_name, extra_keywords)) {
      return true;
    }
  }
  if (target.m_Start >= target.m_End || target.m_End > text.size()) {
    return false;
  }

  std::vector<Span> candidate_comments;
  const size_t ls = line_start_of(text, target.m_Start);
  const size_t first_le = line_end_of(text, target.m_Start);
  const size_t end_le = line_end_of(text, target.m_End);

  // 1. Same-line leading comments (`/* unused */ x: i32`) and comments inside
  // `target`.
  collect_comments_overlapping(
      index, {arm_only ? target.m_Start : ls, outer_only ? target.m_Start : target.m_End},
      candidate_comments);
  // 2. Trailing comment on the first line of `target` (e.g. multi-line `fn
  // unused() { // keep`).
  if (!outer_only && !arm_only) {
    collect_comments_overlapping(index, {target.m_Start, first_le},
                                 candidate_comments);
  }
  // 3. Trailing comment after `target.end` on its ending line (`let x = 1; //
  // keep`).
  for (const auto& c : index.comments) {
    if (c.m_Start < target.m_End) {
      continue;
    }
    if (c.m_Start > end_le) {
      break;
    }
    if (only_ws_or_statement_delim(
            text.substr(target.m_End, c.m_Start - target.m_End))) {
      candidate_comments.push_back(c);
    }
  }

  // 4. Contiguous comment lines (or `@attr` lines directly beneath comments)
  // above `target.start`.
  size_t cursor =
      arm_only && !line_is_blank(text.substr(ls, target.m_Start - ls)) ? 0 : ls;
  while (cursor > 0) {
    const size_t prev_end = cursor - 1;
    const size_t prev_start = line_start_of(text, prev_end);
    const std::string_view line = text.substr(prev_start, prev_end - prev_start);
    if (line_is_blank(line)) {
      break;
    }
    size_t non_ws = 0;
    while (non_ws < line.size() && (line[non_ws] == ' ' || line[non_ws] == '\t')) {
      ++non_ws;
    }
    if (non_ws < line.size() && line[non_ws] == '@') {
      cursor = prev_start;
      continue;
    }
    std::vector<Span> on_line;
    collect_comments_overlapping(index, {prev_start, prev_end}, on_line);
    if (on_line.empty()) {
      break;
    }
    // Only treat the line as a pure comment line when nothing precedes the
    // first comment except ws.
    bool code_before_comment = false;
    const size_t first_c = on_line.front().m_Start;
    if (first_c > prev_start) {
      code_before_comment =
          !line_is_blank(text.substr(prev_start, first_c - prev_start));
    }
    if (code_before_comment) {
      break;
    }
    candidate_comments.insert(candidate_comments.end(), on_line.begin(),
                              on_line.end());
    cursor = prev_start;
  }

  for (const auto& c : candidate_comments) {
    if (c.m_End <= text.size() && c.m_Start < c.m_End &&
        !(index.structured && is_lint_directive(text_of(source, c))) &&
        comment_allows(text.substr(c.m_Start, c.m_End - c.m_Start), lower_code,
                       rule_name, extra_keywords)) {
      return true;
    }
  }
  return false;
}

Span find_ident_span(const Source& source, Span range, std::string_view name) {
  if (name.empty() || range.m_End > source.m_Text.size() ||
      range.m_Start >= range.m_End) {
    return range;
  }
  const std::string_view text = source.m_Text;
  size_t i = range.m_Start;
  while (i < range.m_End) {
    if (text[i] == '/' && i + 1 < range.m_End && text[i + 1] == '/') {
      i += 2;
      while (i < range.m_End && text[i] != '\n') {
        ++i;
      }
      continue;
    }
    if (text[i] == '/' && i + 1 < range.m_End && text[i + 1] == '*') {
      i += 2;
      while (i + 1 < range.m_End && !(text[i] == '*' && text[i + 1] == '/')) {
        ++i;
      }
      i = (i + 1 < range.m_End) ? i + 2 : range.m_End;
      continue;
    }
    if (text[i] == '\'') {
      i = std::min(skip_quoted_literal(text, i, text[i]), range.m_End);
      continue;
    }
    if (word_byte(text[i]) &&
        std::isdigit(static_cast<unsigned char>(text[i])) == 0) {
      const size_t start = i;
      while (i < range.m_End && word_byte(text[i])) {
        ++i;
      }
      if (text.substr(start, i - start) == name) {
        return {start, i};
      }
      continue;
    }
    ++i;
  }
  return range;
}

Span find_decl_name_span(const Source& source, Span range,
                         std::string_view decl_name, std::string_view kw) {
  std::string_view short_name = decl_name;
  if (const size_t dot = decl_name.rfind('.'); dot != std::string_view::npos) {
    short_name = decl_name.substr(dot + 1);
  }
  Span search = range;
  if (!kw.empty() && range.m_End <= source.m_Text.size() &&
      range.m_Start < range.m_End) {
    const Span kw_span = find_ident_span(source, range, kw);
    if (kw_span.m_End < range.m_End && kw_span.m_End - kw_span.m_Start == kw.size()) {
      search.m_Start = kw_span.m_End;
    }
  }
  // For methods `fn [q::]Type<T>.name`, advance past `.` if one appears before
  // `(`.
  if (decl_name.find('.') != std::string_view::npos &&
      search.m_End <= source.m_Text.size()) {
    const std::string_view slice = source.m_Text;
    for (size_t i = search.m_Start;
         i < search.m_End && slice[i] != '(' && slice[i] != '{'; ++i) {
      if (slice[i] == '.') {
        search.m_Start = i + 1;
        break;
      }
    }
  }
  return find_ident_span(source, search, short_name);
}

bool contains_as_keyword(std::string_view text) {
  size_t i = 0;
  const size_t n = text.size();
  while (i < n) {
    if (text[i] == '\'') {
      i = skip_quoted_literal(text, i, text[i]);
      continue;
    }
    if (text[i] == '/' && i + 1 < n && text[i + 1] == '/') {
      i += 2;
      while (i < n && text[i] != '\n') {
        ++i;
      }
      continue;
    }
    if (text[i] == '/' && i + 1 < n && text[i + 1] == '*') {
      i += 2;
      while (i + 1 < n && !(text[i] == '*' && text[i + 1] == '/')) {
        ++i;
      }
      i = (i + 1 < n) ? i + 2 : n;
      continue;
    }
    if (word_byte(text[i]) &&
        std::isdigit(static_cast<unsigned char>(text[i])) == 0) {
      const size_t start = i;
      while (i < n && word_byte(text[i])) {
        ++i;
      }
      if (text.substr(start, i - start) == "as") {
        return true;
      }
      continue;
    }
    ++i;
  }
  return false;
}

}  // namespace Agni
