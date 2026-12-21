#include "lsp/CompletionInternal.hpp"

#include "analysis/ResolutionIndex.hpp"
#include "lsp/TextScan.hpp"
#include "sema/NameLookup.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::lsp {

bool IdentifierChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_';
}

size_t SkipBlankBack(const std::string& text, size_t at) {
  while (at > 0 && std::isspace(static_cast<unsigned char>(text[at - 1]))) {
    --at;
  }
  return at;
}

size_t WordBack(const std::string& text, size_t at) {
  while (at > 0 && IdentifierChar(text[at - 1])) {
    --at;
  }
  return at;
}

// The word that ends at `end` after skipping blanks back, and where it starts.
std::pair<std::string_view, size_t> WordBefore(const std::string& text,
                                               size_t end) {
  end = SkipBlankBack(text, end);
  const auto start = WordBack(text, end);
  return {std::string_view(text).substr(start, end - start), start};
}

// A hover detail without its `module m` first line.
std::string ShortDetail(std::string detail) {
  if (detail.starts_with("module ")) {
    const auto line = detail.find('\n');
    if (line != std::string::npos) {
      detail.erase(0, line + 1);
    }
  }
  return detail;
}

bool StartsWithFolded(const std::string& label, const std::string& prefix) {
  if (prefix.size() > label.size()) {
    return false;
  }
  for (size_t i = 0; i < prefix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(label[i])) !=
        std::tolower(static_cast<unsigned char>(prefix[i]))) {
      return false;
    }
  }
  return true;
}

Lexical Scan(const std::string& text, size_t end) {
  Lexical result;
  size_t i = 0;
  while (i < end) {
    if (text.compare(i, 2, "//") == 0) {
      const auto line = text.find('\n', i);
      if (line == std::string::npos || line >= end) {
        result.hidden = true;
        return result;
      }
      i = line;
      continue;
    }
    if (text.compare(i, 2, "/*") == 0) {
      const auto close = text.find("*/", i + 2);
      if (close == std::string::npos || close + 2 > end) {
        result.hidden = true;
        return result;
      }
      i = close + 2;
      continue;
    }
    const char c = text[i];
    if (c == '"') {
      ++i;
      while (i < end && text[i] != '"' && text[i] != '\n') {
        i += text[i] == '\\' ? 2 : 1;
      }
      if (i >= end) {
        result.hidden = true;
        return result;
      }
      ++i;
      continue;
    }
    if (c == '(' || c == '[' || c == '{') {
      result.open.push_back(c);
    } else if ((c == ')' || c == ']' || c == '}') && !result.open.empty()) {
      result.open.pop_back();
    }
    ++i;
  }
  return result;
}

// The word at `start` is (part of) the module declaration's name: `module
// a::b|;`, the file's first token (the parser needs it first; only blanks and
// comments come before it). A probe there renames the root module: the checker
// records nothing for it and the recheck refuses its base
// ("module name"), so it costs full analyses for keywords only (D339). A later
// `module` line (a body, a comment's text) is not the declaration (D340).
bool ModuleNameSlot(const std::string& text, size_t start) {
  size_t at = 0;
  while (at < start) {
    if (text[at] == ' ' || text[at] == '\t' || text[at] == '\r' ||
        text[at] == '\n') {
      ++at;
    } else if (text.compare(at, 2, "//") == 0) {
      at = text.find('\n', at);
    } else if (text.compare(at, 2, "/*") == 0) {
      at = text.find("*/", at + 2);
      at = at == std::string::npos ? at : at + 2;
    } else {
      break;
    }
    if (at == std::string::npos) {
      return false;
    }
  }
  constexpr std::string_view kEyword = "module";
  if (at >= start || text.compare(at, kEyword.size(), kEyword) != 0) {
    return false;
  }
  at += kEyword.size();
  if (at >= start || (text[at] != ' ' && text[at] != '\t')) {
    return false;
  }
  for (; at < start; ++at) {
    const char c = text[at];
    if (c != ' ' && c != '\t' && c != ':' && c != '_' &&
        !std::isalnum(static_cast<unsigned char>(c))) {
      return false;
    }
  }
  return true;
}

namespace {

// The statement being typed at the end of `head` is a `for (` head: the text
// after the last `{`, `}` or `;` starts with the `for` keyword.
bool InForHead(const std::string& head) {
  const auto cut = head.find_last_of("{};");
  size_t at = cut == std::string::npos ? 0 : cut + 1;
  while (at < head.size() &&
         std::isspace(static_cast<unsigned char>(head[at]))) {
    ++at;
  }
  return head.compare(at, 3, "for") == 0 && at + 3 < head.size() &&
         !IdentifierChar(head[at + 3]);
}

// The `{` frame opens a field list: `struct S {`, or a variant's `{` inside
// `enum E {`.
bool DeclaresFields(const std::string& text, const TextScan& scan,
                    int32_t frame) {
  const auto& fields = scan.frames[static_cast<size_t>(frame)];
  const auto [name, name_start] = WordBefore(text, fields.start);
  if (!name.empty() && WordBefore(text, name_start).first == "struct") {
    return true;
  }
  if (name.empty() || fields.parent < 0) {
    return false;
  }
  const auto& body = scan.frames[static_cast<size_t>(fields.parent)];
  if (body.open != '{') {
    return false;
  }
  const auto [enumeration, enumeration_start] = WordBefore(text, body.start);
  return !enumeration.empty() &&
         WordBefore(text, enumeration_start).first == "enum";
}

// A `:` at `colon` ends a binding, parameter, field or return-type introducer.
bool ColonStartsType(const std::string& text, size_t colon) {
  const auto before = SkipBlankBack(text, colon);
  if (before > 0 && text[before - 1] == ')') {
    return true;  // `fn f(): T`
  }
  const auto [name, name_start] = WordBefore(text, colon);
  if (name.empty()) {
    return false;
  }
  const auto [keyword, keyword_start] = WordBefore(text, name_start);
  if (!keyword.empty()) {
    return keyword == "let" || keyword == "var" || keyword == "const" ||
           keyword == "pub";
  }
  const auto previous = SkipBlankBack(text, name_start);
  if (previous == 0) {
    return false;
  }
  const char separator = text[previous - 1];
  const auto scan = ScanText(text, {colon});
  const auto frame = scan.innermost[0];
  if (frame < 0) {
    return false;
  }
  const auto open = scan.frames[static_cast<size_t>(frame)].open;
  if (open == '(') {
    return separator == '(' ||
           separator == ',';  // a parameter; calls never name arguments
  }
  return open == '{' &&
         (separator == '{' || separator == ';' || separator == ',') &&
         DeclaresFields(text, scan, frame);
}

// The `;` right after the type word at `start` when that word ends a `let` /
// `var` binding's annotation with no initializer (`let p: Po;`), else npos.
// Textual: the statement is read back to the previous `;` `{` `}`.
size_t UninitializedBindingEnd(const std::string& text, size_t start) {
  constexpr auto kNone = std::string::npos;
  size_t after = start;
  while (after < text.size() && IdentifierChar(text[after])) {
    ++after;
  }
  while (after < text.size() &&
         std::isspace(static_cast<unsigned char>(text[after]))) {
    ++after;
  }
  if (after >= text.size() || text[after] != ';') {
    return kNone;
  }
  const auto statement = text.find_last_of(";{}", start == 0 ? 0 : start - 1);
  size_t first = statement == kNone ? 0 : statement + 1;
  while (first < start &&
         std::isspace(static_cast<unsigned char>(text[first]))) {
    ++first;
  }
  size_t word_end = first;
  while (word_end < start && IdentifierChar(text[word_end])) {
    ++word_end;
  }
  const std::string_view keyword(text.data() + first, word_end - first);
  return keyword == "let" || keyword == "var" ? after : kNone;
}

}  // namespace

// Probe texts tried in order until the checker records the probe (D232): in
// place; as an initializer field name (`name: 0`); with the open calls /
// indexes closed and the statement ended, for a statement still being typed.
std::vector<std::string> ProbeTexts(const std::string& text, size_t start,
                                    size_t end, const Lexical& lexical) {
  const auto head = text.substr(0, start) + std::string(k_ProbeIdentifier);
  const auto tail = text.substr(end);
  std::vector<std::string> texts{head + tail};
  size_t before = start;
  while (before > 0 &&
         std::isspace(static_cast<unsigned char>(text[before - 1]))) {
    --before;
  }
  const char previous = before ? text[before - 1] : '\0';
  if (!lexical.open.empty() && lexical.open.back() == '{' &&
      (previous == '{' || previous == ',')) {
    texts.push_back(head + ": 0" + tail);
  }
  std::string closers;
  for (auto at = lexical.open.rbegin(); at != lexical.open.rend() && *at != '{';
       ++at) {
    closers += *at == '(' ? ')' : ']';
  }
  if (std::find(lexical.open.begin(), lexical.open.end(), '{') !=
      lexical.open.end()) {
    texts.push_back(head + closers + ";" + tail);
    if (!closers.empty() && closers.find(')') != std::string::npos &&
        InForHead(head)) {
      texts.push_back(head + closers + " {}" + tail);
      size_t tail_after = 0;
      while (tail_after < tail.size() &&
             std::isspace(static_cast<unsigned char>(tail[tail_after]))) {
        ++tail_after;
      }
      if (tail_after < tail.size() && tail[tail_after] == ')') {
        texts.push_back(head + closers + " {}" + tail.substr(tail_after + 1));
      }
    }
  }
  std::vector<std::string> unique;
  for (auto& candidate : texts) {
    if (std::find(unique.begin(), unique.end(), candidate) == unique.end()) {
      unique.push_back(std::move(candidate));
    }
  }
  return unique;
}

// The module qualifier typed before the cursor's name (`geo::`, empty when
// none) when `start` is in a type slot, else nullopt. Walks back over the
// enclosing type (`Result<i32, |`, `&mut |`, `(|)?`) to what introduced it: `:`,
// `as`, `fails` or `type T =`.
std::optional<std::string> TypeSlot(const std::string& text, size_t start) {
  size_t at = start;
  for (;;) {
    const auto colons = SkipBlankBack(text, at);
    if (colons < 2 || text[colons - 1] != ':' || text[colons - 2] != ':') {
      break;
    }
    const auto [segment, segment_start] = WordBefore(text, colons - 2);
    if (segment.empty()) {
      return std::nullopt;
    }
    at = segment_start;
  }
  auto qualifier = text.substr(at, start - at);
  size_t angles = 0, parens = 0, brackets = 0, commas = 0;
  bool first = true;
  const auto introduced = [&] {
    return angles == 0 && parens == 0 && brackets == 0 && commas == 0
               ? std::optional<std::string>(qualifier)
               : std::nullopt;
  };
  for (;; first = false) {
    at = SkipBlankBack(text, at);
    if (at == 0) {
      return std::nullopt;
    }
    const char c = text[at - 1];
    if (IdentifierChar(c)) {
      const auto word_start = WordBack(text, at);
      const std::string_view word(text.data() + word_start, at - word_start);
      if (word == "as" || word == "fails") {
        return introduced();
      }
      if (first && word != "mut" && word != "own") {
        return std::nullopt;  // `i32 |`: a name right before the cursor ends no
                              // type
      }
      at = word_start;
    } else if (c == ':') {
      if (at >= 2 && text[at - 2] == ':') {
        at -= 2;  // a path inside the enclosing type
      } else {
        return ColonStartsType(text, at - 1) ? introduced() : std::nullopt;
      }
    } else if (c == '=') {
      if (at >= 2 && std::string_view("=!<>").find(text[at - 2]) !=
                         std::string_view::npos) {
        return std::nullopt;
      }
      const auto [name, name_start] = WordBefore(text, at - 1);
      return !name.empty() && WordBefore(text, name_start).first == "type"
                 ? introduced()
                 : std::nullopt;
    } else if (std::string_view("&?<>,()[]").find(c) !=
               std::string_view::npos) {
      switch (c) {
        case '>':
          ++angles;
          break;
        case '<':
          if (angles > 0) {
            --angles;
            break;
          }
          if (const auto generic = WordBefore(text, at - 1).first;
              generic != "Result" && generic != "Slice" &&
              generic != "SliceMut") {
            return std::nullopt;
          }
          commas = 0;  // the commas walked so far separate this `<`'s arguments
          break;
        case ',':
          commas += angles == 0 && parens == 0 && brackets == 0 ? 1 : 0;
          break;
        case ')':
          ++parens;
          break;
        case '(':
          if (parens == 0) {
            commas = 0;  // tuple type slots `(A, |)` reset commas to the
                         // enclosing `(`
          } else {
            --parens;  // unmatched: `(T)?` continues outward
          }
          break;
        case ']':
          ++brackets;
          break;
        case '[':
          if (brackets == 0) {
            return std::nullopt;  // an array length is a value
          }
          --brackets;
          break;
        default:  // `&`, `?`
          break;
      }
      --at;
    } else {
      return std::nullopt;
    }
  }
}

// `text` with `type __crux_probe_slot = <qualifier>__crux_probe;` after the
// imports (or the module declaration) and the probe identifier's offset in it,
// or nullopt when the cursor is not past that point.
std::optional<std::pair<std::string, size_t>> SlotProbeText(
    const std::string& text, size_t start, const std::string& qualifier) {
  const auto scan = ScanText(text);
  size_t insert = 0;
  if (!scan.imports.empty()) {
    insert = scan.imports.back().m_End;
  } else {
    for (const auto& cut : scan.Cuts(-1)) {
      if (!cut.comma && cut.end < text.size() && text[cut.end] == ';') {
        insert = cut.next;
        break;
      }
    }
  }
  // 0: no import and no `module` line; the header is mandatory (parser), so the
  // text cannot load and there is no insertion point.
  if (insert == 0 || insert > start) {
    return std::nullopt;
  }
  auto head = text.substr(0, insert) + "\ntype " + std::string(kSlotAlias) +
              " = " + qualifier;
  const size_t focus = head.size();
  auto tail = text.substr(insert);
  // c-debt-batch11: `let p: Po;` (no initializer) is E0901 in the parser, which
  // no statement recovery skips, so the whole probe text failed to load; the
  // probe gives the binding a placeholder initializer (only the alias above is
  // read).
  if (const auto semicolon = UninitializedBindingEnd(text, start);
      semicolon != std::string::npos) {
    tail.insert(semicolon - insert, " = 0");
  }
  return std::pair{head + std::string(k_ProbeIdentifier) + ";\n" + tail, focus};
}

}  // namespace Agni::lsp
