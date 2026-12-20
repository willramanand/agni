#include "lint/SafetyComments.hpp"

#include <utility>

#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "lint/SourceIndex.hpp"
#include "source/SourceFile.hpp"

namespace Agni {

bool is_valid_safety_class(std::string_view tag) {
  if (tag.size() == 2 && tag[0] == 'M' && tag[1] >= '1' && tag[1] <= '7') {
    return true;
  }
  static constexpr std::string_view kClasses[] = {
      "owner", "immutable", "sync", "handle", "confined", "carried",
      "ffi",   "init",      "pun",  "raw-rw", "parts",    "alloc",
  };
  for (const auto valid : kClasses) {
    if (tag == valid) {
      return true;
    }
  }
  return false;
}

void collect_preceding_comments(const Source& source, const SourceIndex& index,
                                Span target, Span trailing_window,
                                std::vector<Span>& out) {
  const std::string_view text = source.m_Text;
  const size_t ls = line_start_of(text, target.m_Start);
  collect_comments_overlapping(index, {ls, target.m_Start}, out);
  if (trailing_window.m_Start < trailing_window.m_End &&
      trailing_window.m_End <= text.size()) {
    collect_comments_overlapping(index, trailing_window, out);
  }
  size_t cursor = ls;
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
    const size_t first_c = on_line.front().m_Start;
    if (first_c > prev_start &&
        !line_is_blank(text.substr(prev_start, first_c - prev_start))) {
      break;
    }
    out.insert(out.end(), on_line.begin(), on_line.end());
    cursor = prev_start;
  }
}

SafetyVerdict inspect_safety_comment(std::string_view text, Span cspan) {
  SafetyVerdict verdict;
  if (cspan.m_Start >= cspan.m_End || cspan.m_End > text.size()) {
    return verdict;
  }
  const std::string_view raw =
      text.substr(cspan.m_Start, cspan.m_End - cspan.m_Start);
  size_t pos = 0;
  while (pos < raw.size()) {
    const size_t nl = raw.find('\n', pos);
    const size_t line_end = nl == std::string_view::npos ? raw.size() : nl;
    std::string_view line = raw.substr(pos, line_end - pos);
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
      line.remove_prefix(1);
    }
    const bool is_doc = line.starts_with("///");
    const size_t safety_pos = line.find("SAFETY");
    if (safety_pos != std::string_view::npos) {
      const bool boundary_ok =
          safety_pos == 0 || !word_byte(line[safety_pos - 1]);
      const size_t after_kw = safety_pos + 6;
      const bool after_ok =
          after_kw == line.size() || !word_byte(line[after_kw]);
      if (boundary_ok && after_ok) {
        if (!is_doc) {
          if (verdict.kind == SafetyParse::Missing) {
            verdict = {SafetyParse::NonDocComment, {}, cspan};
          }
        } else {
          std::string_view tail = line.substr(after_kw);
          if (tail.starts_with('(')) {
            const size_t close = tail.find(')');
            if (close == std::string_view::npos) {
              return {SafetyParse::InvalidClass, std::string(tail), cspan};
            }
            std::string_view tag = tail.substr(1, close - 1);
            while (!tag.empty() &&
                   (tag.front() == ' ' || tag.front() == '\t')) {
              tag.remove_prefix(1);
            }
            while (!tag.empty() && (tag.back() == ' ' || tag.back() == '\t')) {
              tag.remove_suffix(1);
            }
            if (is_valid_safety_class(tag)) {
              return {SafetyParse::Valid, {}, cspan};
            }
            return {SafetyParse::InvalidClass, std::string(tag), cspan};
          }
          if (verdict.kind == SafetyParse::Missing) {
            verdict = {SafetyParse::InvalidClass, "", cspan};
          }
        }
      }
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
  return verdict;
}

void check_safety_target(const Source& source, const SourceIndex& index,
                         Span target, Span trailing_window, Span extra_doc,
                         std::string op, std::string missing_msg,
                         std::vector<Diagnostic>& out) {
  std::vector<Span> comments;
  if (extra_doc.m_Start < extra_doc.m_End && extra_doc.m_End <= source.m_Text.size()) {
    comments.push_back(extra_doc);
  }
  collect_preceding_comments(source, index, target, trailing_window, comments);

  SafetyVerdict best;
  for (const Span c : comments) {
    const SafetyVerdict v = inspect_safety_comment(source.m_Text, c);
    if (v.kind == SafetyParse::Valid) {
      return;
    }
    if ((v.kind == SafetyParse::InvalidClass &&
         best.kind != SafetyParse::InvalidClass) ||
        (v.kind == SafetyParse::NonDocComment &&
         best.kind == SafetyParse::Missing)) {
      best = v;
    }
  }

  if (best.kind == SafetyParse::InvalidClass) {
    std::string msg =
        best.bad_tag.empty()
            ? "invalid `/// SAFETY(...)` tag: specify a safety class in "
              "parentheses (owner, immutable, sync, handle, confined, "
              "carried, ffi, init, pun, raw-rw, parts, alloc)"
            : "invalid SAFETY class '" + best.bad_tag +
                  "' (expected owner, immutable, sync, handle, confined, "
                  "carried, ffi, init, pun, raw-rw, parts, alloc)";
    auto d = diagnostic_rules::error(
        source, diagnostic_rules::safety_invalid_tag, best.span, std::move(msg),
        std::move(op),
        "Tag unsafe code with `/// SAFETY(<class>): <justification>`.");
    out.push_back(std::move(d));
    return;
  }

  std::string note =
      best.kind == SafetyParse::NonDocComment
          ? "Use a `/// SAFETY(<class>): <justification>` doc comment rather "
            "than `//`."
          : "Document the safety invariant above the unsafe construct using "
            "`/// SAFETY(<class>): <justification>`.";
  auto d = diagnostic_rules::error(source, diagnostic_rules::safety_missing_tag,
                                   target, std::move(missing_msg),
                                   std::move(op), std::move(note));
  out.push_back(std::move(d));
}

}  // namespace Agni
