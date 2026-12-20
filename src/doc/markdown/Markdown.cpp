#include "doc/markdown/Markdown.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "utf8.h"

// A line-for-line port of scripts/build_manual.py's Converter: each function
// names the Python method it mirrors, and regexes are spelled out as scans with
// the same match rules (Python `\s` / `\w`; a non-ASCII byte counts as a word
// character, D322).
namespace crux::doc {
namespace {

struct Failure {
  size_t line;
  std::string message;
};

template <typename Value>
using RenderResult = std::expected<Value, Failure>;

[[nodiscard]] auto Fail(size_t line, std::string message)
    -> std::unexpected<Failure> {
  return std::unexpected(Failure{line, std::move(message)});
}

bool Space(char c) {
  auto u = static_cast<unsigned char>(c);
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' ||
         c == '\f' || (u >= 0x1c && u <= 0x1f);
}

bool Word(char c) {
  auto u = static_cast<unsigned char>(c);
  return u >= 0x80 || std::isalnum(u) || c == '_';
}

bool Digit(char c) { return c >= '0' && c <= '9'; }

std::string_view Lstrip(std::string_view text) {
  while (!text.empty() && Space(text.front())) {
    text.remove_prefix(1);
  }
  return text;
}

std::string_view Strip(std::string_view text) {
  text = Lstrip(text);
  while (!text.empty() && Space(text.back())) {
    text.remove_suffix(1);
  }
  return text;
}

std::vector<std::string_view> SplitWords(std::string_view text) {
  std::vector<std::string_view> words;
  size_t at = 0;
  while (at < text.size()) {
    while (at < text.size() && Space(text[at])) {
      ++at;
    }
    size_t end = at;
    while (end < text.size() && !Space(text[end])) {
      ++end;
    }
    if (end > at) {
      words.push_back(text.substr(at, end - at));
    }
    at = end;
  }
  return words;
}

// html.escape(text, quote)
std::string Escape(std::string_view text, bool quote) {
  std::string out;
  out.reserve(text.size());
  for (char c : text) {
    switch (c) {
      case '&':
        out += "&amp;";
        break;
      case '<':
        out += "&lt;";
        break;
      case '>':
        out += "&gt;";
        break;
      case '"':
        out += quote ? "&quot;" : "\"";
        break;
      case '\'':
        out += quote ? "&#x27;" : "'";
        break;
      default:
        out += c;
    }
  }
  return out;
}

// Code point ranges (>= 0x80) Python's str.isprintable() rejects, sorted
// (D349).
constexpr std::array<uint32_t, 2> kNonprintable[] = {
#include "doc/markdown/NonPrintable.inc"
};

// Python repr() of a plain string, for error messages.
std::string Repr(std::string_view text) {
  char quote = text.find('\'') != std::string_view::npos &&
                       text.find('"') == std::string_view::npos
                   ? '"'
                   : '\'';
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(1, quote);
  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    auto byte = static_cast<unsigned char>(c);
    if (byte >= 0x80) {
      // D349: a code point Python's isprintable() rejects escapes as `\xhh` /
      // `\uhhhh` /
      // `\Uhhhhhhhh`; printable ones (and invalid bytes) pass through.
      const auto* bytes =
          reinterpret_cast<const unsigned char*>(text.data()) + i;
      const auto scalar = crux_utf8_decode(bytes, text.size() - i);
      if (scalar.width == 0) {
        out += c;
        continue;
      }
      const uint32_t cp = scalar.value;
      const auto* range = std::upper_bound(
          std::begin(kNonprintable), std::end(kNonprintable), cp,
          [](uint32_t value, const std::array<uint32_t, 2>& r) {
            return value < r[0];
          });
      if (range != std::begin(kNonprintable) && cp <= (*std::prev(range))[1]) {
        const int digits = cp < 0x100 ? 2 : cp < 0x10000 ? 4 : 8;
        out += digits == 2 ? "\\x" : digits == 4 ? "\\u" : "\\U";
        for (int shift = (digits - 1) * 4; shift >= 0; shift -= 4) {
          out += kHex[(cp >> shift) & 15];
        }
      } else {
        out.append(text.substr(i, scalar.width));
      }
      i += scalar.width - 1;
      continue;
    }
    if (c == '\\' || c == quote) {
      out += '\\';
      out += c;
    } else if (c == '\t') {
      out += "\\t";
    } else if (c == '\n') {
      out += "\\n";
    } else if (c == '\r') {
      out += "\\r";
    } else if (byte < 0x20 || byte == 0x7f) {
      out += "\\x";
      out += kHex[byte >> 4];
      out += kHex[byte & 15];
    } else {
      out += c;
    }
  }
  return out + quote;
}

std::string WithoutMarks(std::string_view text) {
  std::string out;
  for (char c : text) {
    if (c != '`' && c != '*') {
      out += c;
    }
  }
  return out;
}

// Keep heading IDs in sync with build_manual.py and diagnostic chapter links.
std::string Slug(std::string_view text) {
  std::string out;
  size_t spaces = 0;
  for (char c : text) {
    if (c == ' ' && !out.empty()) {
      ++spaces;
    } else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || Digit(c) ||
               c == '_' || c == '-') {
      out.append(spaces, '-');
      spaces = 0;
      out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
  }
  return out.empty() ? "section" : out;
}

std::string HtmlName(std::string_view md_name) {
  return md_name == "README.md"
             ? "index.html"
             : std::string(md_name.substr(0, md_name.size() - 3)) + ".html";
}

bool RawHtml(std::string_view text) {
  static constexpr std::array<std::string_view, 36> kTags = {
      "a",       "abbr",   "b",     "blockquote", "br",      "code",
      "details", "div",    "em",    "h1",         "h2",      "h3",
      "h4",      "h5",     "h6",    "hr",         "i",       "img",
      "kbd",     "li",     "ol",    "p",          "pre",     "script",
      "span",    "strong", "style", "sub",        "summary", "sup",
      "table",   "td",     "th",    "tr",         "u",       "ul"};
  for (size_t at = text.find('<'); at != std::string_view::npos;
       at = text.find('<', at + 1)) {
    if (text.substr(at, 4) == "<!--") {
      return true;
    }
    size_t name = at + 1 + (at + 1 < text.size() && text[at + 1] == '/');
    for (auto tag : kTags) {
      if (name + tag.size() >= text.size()) {
        continue;
      }
      bool same = true;
      for (size_t i = 0; i < tag.size(); ++i) {
        same =
            same &&
            std::tolower(static_cast<unsigned char>(text[name + i])) == tag[i];
      }
      char next = text[name + tag.size()];
      if (same && (Space(next) || next == '/' || next == '>')) {
        return true;
      }
    }
  }
  return false;
}

// Converter.emphasis: `\*\*(?!\s)(.+?)(?<!\s)\*\*` -> strong, then
// `(?<![\w*])\*(?![\s*])(.+?)(?<![\s*])\*(?![\w*])` -> em.
// A closer test never looks at the opener, so once a scan from `i` finds none,
// no later opener can close either: `no_strong` / `no_em` stop the rescans that
// made `*a *a *a ...` quadratic.
std::string Emphasis(std::string_view text) {
  std::string strong;
  bool no_strong = false, no_em = false;
  for (size_t i = 0; i < text.size();) {
    if (!no_strong && text.substr(i, 2) == "**" && i + 2 < text.size() &&
        !Space(text[i + 2])) {
      size_t j = i + 3;
      while (j + 1 < text.size() &&
             !(text[j] == '*' && text[j + 1] == '*' && !Space(text[j - 1]))) {
        ++j;
      }
      if (j + 1 < text.size()) {
        strong += "<strong>" + std::string(text.substr(i + 2, j - i - 2)) +
                  "</strong>";
        i = j + 2;
        continue;
      }
      no_strong = true;
    }
    strong += text[i++];
  }
  std::string_view s = strong;
  auto closes = [&](size_t j) {
    return s[j] == '*' && !Space(s[j - 1]) && s[j - 1] != '*' &&
           (j + 1 == s.size() || (!Word(s[j + 1]) && s[j + 1] != '*'));
  };
  std::string out;
  for (size_t i = 0; i < s.size();) {
    if (!no_em && s[i] == '*' &&
        (i == 0 || (!Word(s[i - 1]) && s[i - 1] != '*')) && i + 1 < s.size() &&
        !Space(s[i + 1]) && s[i + 1] != '*') {
      size_t j = i + 2;
      while (j < s.size() && !closes(j)) {
        ++j;
      }
      if (j < s.size()) {
        out += "<em>" + std::string(s.substr(i + 1, j - i - 1)) + "</em>";
        i = j + 1;
        continue;
      }
      no_em = true;
    }
    out += s[i++];
  }
  return out;
}

// Replaces `\0<n>\0` placeholders with held[n].
std::string Unhold(std::string_view text,
                   const std::vector<std::string>& held) {
  std::string out;
  for (size_t i = 0; i < text.size();) {
    if (text[i] == '\0') {
      size_t end = text.find('\0', i + 1);
      out += held[std::stoul(std::string(text.substr(i + 1, end - i - 1)))];
      i = end + 1;
    } else {
      out += text[i++];
    }
  }
  return out;
}

std::string Hold(std::vector<std::string>& held, std::string html) {
  held.push_back(std::move(html));
  return '\0' + std::to_string(held.size() - 1) + '\0';
}

struct LinkMatch {
  std::string_view label, target;
  size_t end;
};

// The two forward scans of LINK_RE, answered without rescanning (a `[` run with
// no closing `]`, or
// `[a](bbbb[a](bbbb...` without a `)`, rescanned to the end of the text per
// `[`: quadratic). Memory is one index per `]` and per backtick, never a table
// per input byte. `close(i)` = where a label scan starting at `i` ends (first
// `]` outside a backtick pair; `npos` = none or an unpaired backtick): the
// nearest `]` or backtick at or after `i`, and a backtick answers with the
// memoized result of the scan from the next backtick on (`tick_close_`).
// `stop(i)` = first `)` or space at or after `i`: a binary search over their
// indexes, right for queries in any order (match_link asks at `close(pos + 1) +
// 2`, which can be smaller for a later
// `[` whose label scan ends inside an earlier one's backtick pair).
class LinkScan {
 public:
  explicit LinkScan(std::string_view text) {
    for (size_t i = 0; i < text.size(); ++i) {
      if (text[i] == ']') {
        closers_.push_back(i);
      } else if (text[i] == '`') {
        ticks_.push_back(i);
      }
      if (text[i] == ')' || Space(text[i])) {
        stops_.push_back(i);
      }
    }
    tick_close_.assign(ticks_.size(), std::string_view::npos);
    for (size_t k = ticks_.size(); k-- > 0;) {
      tick_close_[k] = k + 1 < ticks_.size() ? Close(ticks_[k + 1] + 1)
                                             : std::string_view::npos;
    }
  }

  size_t Close(size_t from) const {
    auto closer = std::lower_bound(closers_.begin(), closers_.end(), from);
    auto tick = std::lower_bound(ticks_.begin(), ticks_.end(), from);
    const size_t closer_at =
        closer == closers_.end() ? std::string_view::npos : *closer;
    const size_t tick_at =
        tick == ticks_.end() ? std::string_view::npos : *tick;
    if (closer_at < tick_at) {
      return closer_at;
    }
    if (tick_at == std::string_view::npos) {
      return std::string_view::npos;  // both npos: no `]` and no backtick left
    }
    return tick_close_[static_cast<size_t>(tick - ticks_.begin())];
  }

  size_t Stop(size_t from) const {
    auto found = std::lower_bound(stops_.begin(), stops_.end(), from);
    return found == stops_.end() ? std::string_view::npos : *found;
  }

 private:
  std::vector<size_t> closers_, ticks_, tick_close_, stops_;
};

// LINK_RE `\[((?:[^\]`]|`[^`]*`)+)\]\(([^)\s]+)\)` anchored at `pos`.
std::optional<LinkMatch> MatchLink(std::string_view text, size_t pos,
                                   const LinkScan& scan) {
  const size_t at = scan.Close(pos + 1);
  if (at == std::string_view::npos || at == pos + 1 || at + 1 >= text.size() ||
      text[at + 1] != '(') {
    return std::nullopt;
  }
  const size_t target = at + 2, stop = scan.Stop(target);
  if (stop == target || stop >= text.size() || text[stop] != ')') {
    return std::nullopt;
  }
  return LinkMatch{text.substr(pos + 1, at - pos - 1),
                   text.substr(target, stop - target), stop + 1};
}

struct Marker {
  size_t indent;
  bool ordered;
  std::string_view rest;
};

// `^(\s*)([-*]|\d+\.)\s+(.*)$`
std::optional<Marker> MatchMarker(std::string_view line) {
  size_t at = 0;
  while (at < line.size() && Space(line[at])) {
    ++at;
  }
  size_t indent = at;
  bool ordered = false;
  if (at < line.size() && (line[at] == '-' || line[at] == '*')) {
    ++at;
  } else if (at < line.size() && Digit(line[at])) {
    while (at < line.size() && Digit(line[at])) {
      ++at;
    }
    if (at >= line.size() || line[at] != '.') {
      return std::nullopt;
    }
    ++at, ordered = true;
  } else {
    return std::nullopt;
  }
  if (at >= line.size() || !Space(line[at])) {
    return std::nullopt;
  }
  while (at < line.size() && Space(line[at])) {
    ++at;
  }
  return Marker{indent, ordered, line.substr(at)};
}

class Converter {
 public:
  Converter(std::string_view text, const MarkdownOptions& options)
      : options_(options) {
    std::string normal;
    for (size_t i = 0; i < text.size(); ++i) {
      if (!(text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n')) {
        normal += text[i];
      }
    }
    for (size_t at = 0;;) {
      size_t end = normal.find('\n', at);
      lines_.push_back(normal.substr(at, end - at));
      if (end == std::string::npos) {
        break;
      }
      at = end + 1;
    }
  }

  [[nodiscard]] auto Convert() -> RenderResult<std::string> {
    std::vector<std::string> out;
    for (size_t i = 0; i < lines_.size();) {
      auto next = Block(out, i);
      if (!next) return std::unexpected(std::move(next.error()));
      i = *next;
    }
    if (options_.require_title && title_.empty()) {
      return Fail(1, "no `#` title");
    }
    std::string html;
    for (size_t i = 0; i < out.size(); ++i) {
      html += (i ? "\n" : "") + out[i];
    }
    return html;
  }

  std::string title_;

 private:
  // Only the outer conversion publishes the accumulated blocks and title.
  // Each block returns its next line or the first error in source order.
  [[nodiscard]] auto Block(std::vector<std::string>& out, size_t i)
      -> RenderResult<size_t> {
    const std::string_view line = lines_[i];
    if (Strip(line).empty()) return i + 1;
    if (line.starts_with("```")) return Code(out, i);
    if (line.starts_with('#')) return Heading(out, line, i);
    if (Lstrip(line).starts_with('|')) return Table(out, i);
    if (line.starts_with('>')) return Quote(out, i);
    if (MatchMarker(line)) return List(out, i);
    return Paragraph(out, i);
  }

  [[nodiscard]] auto PlainText(std::string_view text, size_t line)
      -> RenderResult<std::string> {
    if (text.find('\0') != std::string_view::npos) {
      return Fail(line, "NUL character in text");
    }
    if (text.find("![") != std::string_view::npos) {
      return Fail(line, "images are not supported");
    }
    if (RawHtml(text)) {
      return Fail(line, "raw HTML is not supported");
    }
    return Escape(text, false);
  }

  [[nodiscard]] auto InlineText(std::string_view text, size_t line)
      -> RenderResult<std::string> {
    size_t ticks = 0;
    for (char c : text) {
      ticks += c == '`';
    }
    if (ticks % 2) {
      return Fail(line, "unbalanced inline code backtick");
    }
    std::string out;
    std::vector<std::string> held;
    std::string buf;
    std::optional<LinkScan> scan;  // built at the first `[`
    for (size_t pos = 0; pos < text.size();) {
      char c = text[pos];
      if (c == '`') {
        size_t end = text.find('`', pos + 1);
        if (end == std::string_view::npos) {  // a link target took the pair's
                                              // other half
          return Fail(line, "unbalanced inline code backtick");
        }
        auto prefix = PlainText(buf, line);
        if (!prefix) return prefix;
        out += *prefix;
        buf.clear();
        out +=
            Hold(held, "<code>" +
                           Escape(text.substr(pos + 1, end - pos - 1), false) +
                           "</code>");
        pos = end + 1;
        continue;
      }
      if (c == '[' && !scan) {
        scan.emplace(text);
      }
      auto match = c == '[' ? MatchLink(text, pos, *scan) : std::nullopt;
      if (match) {
        if (buf.ends_with('!')) {
          return Fail(line, "images are not supported");
        }
        auto prefix = PlainText(buf, line);
        if (!prefix) return prefix;
        out += *prefix;
        buf.clear();
        auto label = InlineLabel(match->label, line);
        if (!label) return label;
        auto target = Link(match->target, line);
        if (!target) return target;
        auto href = Escape(*target, true);
        std::string anchor = "<a href=\"";
        anchor += href;
        anchor += "\">";
        anchor += *label;
        anchor += "</a>";
        out += Hold(held, std::move(anchor));
        pos = match->end;
        continue;
      }
      buf += c;
      ++pos;
    }
    auto suffix = PlainText(buf, line);
    if (!suffix) return suffix;
    out += *suffix;
    return Unhold(Emphasis(out), held);
  }

  [[nodiscard]] auto InlineLabel(std::string_view label, size_t line)
      -> RenderResult<std::string> {
    std::vector<std::string> held;
    std::string text;
    size_t index = 0;
    for (size_t at = 0;; ++index) {
      size_t end = label.find('`', at);
      auto part =
          label.substr(at, end == std::string_view::npos ? end : end - at);
      if (index % 2) {
        text += Hold(held, "<code>" + Escape(part, false) + "</code>");
      } else {
        auto plain = PlainText(part, line);
        if (!plain) return plain;
        text += *plain;
      }
      if (end == std::string_view::npos) {
        break;
      }
      at = end + 1;
    }
    return Unhold(Emphasis(text), held);
  }

  [[nodiscard]] auto Link(std::string_view target, size_t line)
      -> RenderResult<std::string> {
    if (target.starts_with("http://") || target.starts_with("https://") ||
        target.starts_with('#')) {
      return std::string(target);
    }
    auto hash = target.find('#');
    auto path = target.substr(0, hash);
    auto anchor = hash == std::string_view::npos ? std::string_view()
                                                 : target.substr(hash + 1);
    if (!path.ends_with(".md")) {
      return Fail(line, "unsupported link target " + Repr(target) +
                            " (only chapter .md paths, #anchors, http(s))");
    }
    if (!options_.known.contains(path)) {
      return Fail(line, "dangling chapter link " + Repr(target));
    }
    return HtmlName(path) + (anchor.empty() ? "" : "#" + std::string(anchor));
  }

  [[nodiscard]] auto Heading(std::vector<std::string>& out,
                             std::string_view line, size_t index)
      -> RenderResult<size_t> {
    const size_t line_no = index + 1;
    size_t level = 0;
    while (level < line.size() && line[level] == '#') {
      ++level;
    }
    auto rest = line.substr(level);
    if (level > 3 || rest.empty() || rest[0] != ' ') {
      return Fail(line_no,
                  "bad heading (ATX `#` to `###` followed by a space)");
    }
    size_t lead = rest.find_first_not_of(' ');
    std::string_view text;
    if (lead == std::string_view::npos) {
      if (rest.size() < 2) {
        return Fail(line_no,
                    "bad heading (ATX `#` to `###` followed by a space)");
      }
      text = " ";
    } else {
      text = rest.substr(lead);
      text = text.substr(0, text.find_last_not_of(' ') + 1);
    }
    if (level == 1) {
      if (!title_.empty()) {
        return Fail(line_no, "more than one `#` title");
      }
      title_ = WithoutMarks(text);
    }
    auto base = Slug(WithoutMarks(text));
    auto ident = base;
    for (int n = 2; ids_.contains(ident); ++n) {
      ident = base + "-" + std::to_string(n);
    }
    ids_.insert(ident);
    auto tag = std::to_string(level);
    auto rendered = InlineText(text, line_no);
    if (!rendered) return std::unexpected(std::move(rendered.error()));
    out.push_back("<h" + tag + " id=\"" + ident + "\">" + *rendered + "</h" +
                  tag + ">");
    return index + 1;
  }

  static std::string Badge(std::string_view info) {
    auto words = SplitWords(info);
    if (words.empty() || words[0] != "agni") {
      return "";
    }
    for (size_t at = info.find("expect-error="); at != std::string_view::npos;
         at = info.find("expect-error=", at + 1)) {
      size_t start = at + 13, end = start;
      while (end < info.size() && Word(info[end])) {
        ++end;
      }
      if (end > start) {
        return "error " + std::string(info.substr(start, end - start));
      }
    }
    if (info.find("expect-panic") != std::string_view::npos) {
      return "run, panics";
    }
    auto has = [&](std::string_view w) {
      for (auto each : words) {
        if (each == w) {
          return true;
        }
      }
      return false;
    };
    if (has("ignore")) {
      return "not run";
    }
    return has("run") ? "run" : "check";
  }

  [[nodiscard]] auto Code(std::vector<std::string>& out, size_t i)
      -> RenderResult<size_t> {
    auto info = Strip(std::string_view(lines_[i]).substr(3));
    size_t start = i + 1;
    std::string body;
    for (++i; i < lines_.size() && !lines_[i].starts_with("```"); ++i) {
      body += (i == start ? "" : "\n") + lines_[i];
    }
    if (i >= lines_.size()) {
      return Fail(start, "unterminated code fence");
    }
    auto mark = Badge(info);
    std::string caption;
    if (!mark.empty()) {
      caption = "<div class=\"cap\"><span class=\"badge\">" +
                Escape(mark, false) + "</span>";
      for (size_t at = info.find("file="); at != std::string_view::npos;
           at = info.find("file=", at + 1)) {
        size_t end = at + 5;
        while (end < info.size() && !Space(info[end])) {
          ++end;
        }
        if ((at == 0 || !Word(info[at - 1])) && end > at + 5) {
          caption += " <span class=\"file\">" +
                     Escape(info.substr(at + 5, end - at - 5), false) +
                     "</span>";
          break;
        }
      }
      caption += "</div>";
    }
    auto words = SplitWords(info);
    std::string cls =
        words.empty() ? "" : " class=\"lang-" + Escape(words[0], true) + "\"";
    out.push_back("<div class=\"code\">" + caption + "<pre><code" + cls + ">" +
                  Escape(body, false) + "</code></pre></div>");
    return i + 1;
  }

  static std::vector<std::string> Cells(std::string_view row) {
    auto inner = row.size() >= 2 && row.ends_with('|')
                     ? row.substr(1, row.size() - 2)
                     : row.substr(std::min<size_t>(1, row.size()));
    std::vector<std::string> parts;
    std::string cur;
    bool tick = false;
    for (size_t index = 0; index < inner.size();) {
      char c = inner[index];
      if (c == '\\' && inner.substr(index + 1, 1) == "|") {
        cur += '|';
        index += 2;
        continue;
      }
      if (c == '`') {
        tick = !tick;
      }
      if (c == '|' && !tick) {
        parts.emplace_back(Strip(cur));
        cur.clear();
      } else {
        cur += c;
      }
      ++index;
    }
    parts.emplace_back(Strip(cur));
    return parts;
  }

  [[nodiscard]] auto Table(std::vector<std::string>& out, size_t i)
      -> RenderResult<size_t> {
    std::vector<std::string_view> rows;
    size_t start = i;
    for (; i < lines_.size() && Lstrip(lines_[i]).starts_with('|'); ++i) {
      rows.push_back(Strip(lines_[i]));
    }
    auto separator = [](std::string_view row) {
      if (row.size() < 3 || row.front() != '|' || row.back() != '|') {
        return false;
      }
      for (char c : row.substr(1, row.size() - 2)) {
        if (!Space(c) && c != ':' && c != '|' && c != '-') {
          return false;
        }
      }
      return true;
    };
    if (rows.size() < 2 || !separator(rows[1])) {
      return Fail(start + 1,
                  "table needs a header row and a `|---|` separator");
    }
    auto head = Cells(rows[0]);
    std::string html = "<table><thead><tr>";
    for (const auto& cell : head) {
      auto rendered = InlineText(cell, start + 1);
      if (!rendered) return std::unexpected(std::move(rendered.error()));
      html += "<th>" + *rendered + "</th>";
    }
    out.push_back(html + "</tr></thead><tbody>");
    for (size_t offset = 2; offset < rows.size(); ++offset) {
      auto row = Cells(rows[offset]);
      if (row.size() != head.size()) {
        return Fail(start + offset + 1,
                    "table row has " + std::to_string(row.size()) +
                        " cells, header has " + std::to_string(head.size()));
      }
      html = "<tr>";
      for (const auto& cell : row) {
        auto rendered = InlineText(cell, start + offset + 1);
        if (!rendered) return std::unexpected(std::move(rendered.error()));
        html += "<td>" + *rendered + "</td>";
      }
      out.push_back(html + "</tr>");
    }
    out.push_back("</tbody></table>");
    return i;
  }

  [[nodiscard]] auto Quote(std::vector<std::string>& out, size_t i)
      -> RenderResult<size_t> {
    size_t start = i;
    std::string text;
    for (; i < lines_.size() && lines_[i].starts_with('>'); ++i) {
      text += (i == start ? "" : " ") +
              std::string(Strip(std::string_view(lines_[i]).substr(1)));
    }
    auto rendered = InlineText(text, start + 1);
    if (!rendered) return std::unexpected(std::move(rendered.error()));
    out.push_back("<blockquote class=\"note\"><p>" + *rendered +
                  "</p></blockquote>");
    return i;
  }

  [[nodiscard]] auto List(std::vector<std::string>& out, size_t i)
      -> RenderResult<size_t> {
    struct Item {
      size_t indent;
      bool ordered;
      std::string text;
      size_t line;
    };
    std::vector<Item> items;
    for (; i < lines_.size(); ++i) {
      std::string_view line = lines_[i];
      if (auto marker = MatchMarker(line)) {
        items.push_back({marker->indent, marker->ordered,
                         std::string(marker->rest), i + 1});
      } else if (!Strip(line).empty() && line.starts_with(' ') &&
                 !items.empty()) {
        items.back().text += " " + std::string(Strip(line));
      } else {
        break;
      }
    }
    std::vector<std::pair<size_t, std::string>> stack;
    for (const auto& item : items) {
      std::string tag = item.ordered ? "ol" : "ul";
      while (!stack.empty() && item.indent < stack.back().first) {
        out.push_back("</li></" + stack.back().second + ">");
        stack.pop_back();
      }
      if (!stack.empty() && item.indent == stack.back().first) {
        out.push_back("</li>");
      } else if (stack.empty() || item.indent > stack.back().first) {
        out.push_back("<" + tag + ">");
        stack.emplace_back(item.indent, tag);
      }
      auto rendered = InlineText(item.text, item.line);
      if (!rendered) return std::unexpected(std::move(rendered.error()));
      out.push_back("<li>" + *rendered);
    }
    while (!stack.empty()) {
      out.push_back("</li></" + stack.back().second + ">");
      stack.pop_back();
    }
    return i;
  }

  [[nodiscard]] auto Paragraph(std::vector<std::string>& out, size_t i)
      -> RenderResult<size_t> {
    size_t start = i;
    std::string text;
    for (; i < lines_.size(); ++i) {
      std::string_view line = lines_[i];
      auto marker = MatchMarker(line);
      if (Strip(line).empty() || line.starts_with("```") ||
          line.starts_with('#') || line.starts_with('>') ||
          line.starts_with('|') || (marker && marker->indent == 0)) {
        break;
      }
      text += (i == start ? "" : " ") + std::string(Strip(line));
    }
    auto rendered = InlineText(text, start + 1);
    if (!rendered) return std::unexpected(std::move(rendered.error()));
    out.push_back("<p>" + *rendered + "</p>");
    return i;
  }

  const MarkdownOptions& options_;
  std::vector<std::string> lines_;
  std::set<std::string> ids_;
};

}  // namespace

Markdown RenderMarkdown(std::string_view text, const MarkdownOptions& options) {
  Converter converter(text, options);
  auto html = converter.Convert();
  Markdown result;
  if (!html) {
    const auto& failure = html.error();
    result.error = std::to_string(failure.line) + ": " + failure.message;
    return result;
  }
  result.html = std::move(*html);
  result.title = std::move(converter.title_);
  return result;
}

}  // namespace crux::doc
