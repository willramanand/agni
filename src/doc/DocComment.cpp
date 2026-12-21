#include "doc/DocComment.hpp"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Token.hpp"
#include "syntax/Trivia.hpp"

namespace Agni::doc {
namespace {

bool IsDocLine(const std::string& text, const Trivia& trivia) {
  if (trivia.m_Kind != Trivia::Kind::LineComment) {
    return false;
  }
  std::string_view line(text.data() + trivia.m_Span.m_Start,
                        trivia.m_Span.m_End - trivia.m_Span.m_Start);
  return line.starts_with("///") && !line.starts_with("////");
}

// Only spaces / tabs between the line start and `at`: a `///` after code on its
// line is a trailing comment, never the start of a block (it would document the
// next line's item). A UTF-8 byte order mark at the file start is not code:
// `\xEF\xBB\xBF/// x` on line 1 starts a block.
bool StartsLine(const std::string& text, size_t at) {
  while (at > 0 && (text[at - 1] == ' ' || text[at - 1] == '\t')) {
    --at;
  }
  return at == 0 || text[at - 1] == '\n' ||
         (at == 3 && text.starts_with("\xEF\xBB\xBF"));
}

size_t Newlines(const std::string& text, Span span) {
  return static_cast<size_t>(
      std::count(text.begin() + static_cast<std::ptrdiff_t>(span.m_Start),
                 text.begin() + static_cast<std::ptrdiff_t>(span.m_End), '\n'));
}

std::string_view TrimRight(std::string_view text) {
  while (!text.empty() &&
         (text.back() == '\r' || text.back() == ' ' || text.back() == '\t')) {
    text.remove_suffix(1);
  }
  return text;
}

std::string_view TrimLeft(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
    text.remove_prefix(1);
  }
  return text;
}

// Joins lines and drops leading / trailing blank lines.
std::string Join(const std::vector<std::string_view>& lines) {
  size_t first = 0, last = lines.size();
  while (first < last && TrimLeft(lines[first]).empty()) {
    ++first;
  }
  while (last > first && TrimLeft(lines[last - 1]).empty()) {
    --last;
  }
  std::string out;
  for (size_t i = first; i < last; ++i) {
    if (i > first) {
      out += '\n';
    }
    out += lines[i];
  }
  return out;
}

bool IsTagNameChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

}  // namespace

std::vector<DocBlock> DocBlocks(const std::string& text,
                                const std::vector<Trivia>& trivia) {
  std::vector<DocBlock> blocks;
  for (size_t i = 0; i < trivia.size();) {
    if (!IsDocLine(text, trivia[i])) {
      ++i;
      continue;
    }
    DocBlock block{trivia[i].m_Span, std::string::npos};
    size_t next = i + 1;
    if (!StartsLine(text, trivia[i].m_Span.m_Start)) {
      blocks.push_back(block);  // trailing `///`: documents nothing (W0701)
      i = next;
      continue;
    }
    // Extend over `///` lines one newline apart.
    while (next + 1 < trivia.size() &&
           trivia[next].m_Kind == Trivia::Kind::Whitespace &&
           Newlines(text, trivia[next].m_Span) == 1 &&
           trivia[next + 1].m_Span.m_Start == trivia[next].m_Span.m_End &&
           IsDocLine(text, trivia[next + 1])) {
      block.span.m_End = trivia[next + 1].m_Span.m_End;
      next += 2;
    }
    // Directly above a token: at most one newline of whitespace, then no
    // further trivia.
    if (next < trivia.size() && trivia[next].m_Kind == Trivia::Kind::Whitespace &&
        trivia[next].m_Span.m_Start == block.span.m_End &&
        Newlines(text, trivia[next].m_Span) <= 1) {
      auto end = trivia[next].m_Span.m_End;
      bool trivia_follows =
          next + 1 < trivia.size() && trivia[next + 1].m_Span.m_Start == end;
      if (!trivia_follows && end < text.size()) {
        block.target = end;
      }
    }
    blocks.push_back(block);
    i = next;
  }
  return blocks;
}

std::vector<Diagnostic> AttachDocComments(const Source& source,
                                          const std::vector<Token>& tokens,
                                          const std::vector<Trivia>& trivia,
                                          Module& module) {
  // First-token offset -> the doc span of the item starting there.
  std::map<size_t, Span*> items;
  auto register_field = [&](Field& field) {
    // The parser stores a field span from its name. Annotations precede
    // visibility, and the two kinds of annotations are stored separately in
    // source order.
    const auto name = field.m_Span;
    auto first = name.m_Start;
    if (!field.m_Annotations.empty()) {
      first = std::min(first, field.m_Annotations.front().m_Span.m_Start);
    }
    if (!field.m_UserAnnotations.empty()) {
      first = std::min(first, field.m_UserAnnotations.front().m_Span.m_Start);
    }
    // A comment immediately before visibility was also valid before annotations
    // became documentation targets. Keep both spellings tied to one doc slot.
    if (first != name.m_Start) {
      items[first] = &field.m_Doc;
    }
    auto it = std::lower_bound(
        tokens.begin(), tokens.end(), name.m_Start,
        [](const Token& t, size_t at) { return t.m_Span.m_Start < at; });
    const auto prefix = field.m_PackageOnly ? 4 : 1;  // pub(pkg) or pub
    if (it != tokens.end() && it->m_Span.m_Start == name.m_Start &&
        it - tokens.begin() >= prefix && std::prev(it, prefix)->m_Text == "pub") {
      items[std::prev(it, prefix)->m_Span.m_Start] = &field.m_Doc;
    } else {
      items[name.m_Start] = &field.m_Doc;
    }
  };
  if (!tokens.empty() &&
      (tokens.front().m_Text == "module" || !module.m_TargetConditions.empty())) {
    items[tokens.front().m_Span.m_Start] = &module.m_Doc;
  }
  for (auto& function : module.m_Functions) {
    items[function.m_Span.m_Start] = &function.m_Doc;
  }
  for (auto& constant : module.m_Constants) {
    items[constant.m_Span.m_Start] = &constant.m_Doc;
  }
  for (auto& alias : module.m_Aliases) {
    items[alias.m_Span.m_Start] = &alias.m_Doc;
  }
  for (auto& global : module.m_Globals) {
    items[global.m_Span.m_Start] = &global.m_Doc;
  }
  for (auto& structure : module.m_Structures) {
    items[structure.m_Span.m_Start] = &structure.m_Doc;
    for (auto& field : structure.m_Fields) {
      register_field(field);
    }
  }
  for (auto& enumeration : module.m_Enumerations) {
    items[enumeration.m_Span.m_Start] = &enumeration.m_Doc;
    for (auto& variant : enumeration.m_Variants) {
      items[variant.m_Span.m_Start] = &variant.m_Doc;
      for (auto& field : variant.m_Fields) {
        register_field(field);
      }
    }
  }
  // An interface, its requirements and its associated types (W0701 false
  // positive fix).
  for (auto& interface : module.m_Interfaces) {
    items[interface.m_Span.m_Start] = &interface.m_Doc;
    for (auto& requirement : interface.m_Requirements) {
      items[requirement.m_Span.m_Start] = &requirement.m_Doc;
    }
    for (auto& type : interface.m_Types) {
      // An associated type starts at `[ref] type` (AssociatedType::head); its
      // span is the name onward.
      items[type.m_Head == std::string::npos ? type.m_Span.m_Start : type.m_Head] =
          &type.m_Doc;
    }
  }
  // H4.1b: a conformance statement (`ArrayList<T: Share> impl unsafe Share;`
  // states its invariant in the `///` above it, spec 12 rule 7).
  for (auto& conformance : module.m_Conformances) {
    if (conformance.m_Statement) {
      items[conformance.m_TargetSpan.m_Start] = &conformance.m_Doc;
    }
  }
  std::vector<Diagnostic> warnings;
  for (const auto& block : DocBlocks(source.m_Text, trivia)) {
    auto item = block.target == std::string::npos ? items.end()
                                                  : items.find(block.target);
    if (item == items.end() || item->second->m_End != 0) {
      // A SAFETY tag directly above an unsafe block documents the block itself.
      // It has no item doc slot. W0932 still validates the tag and its class.
      auto comment = std::string_view(source.m_Text)
                         .substr(block.span.m_Start + 3,
                                 block.span.m_End - block.span.m_Start - 3);
      if (block.target != std::string::npos &&
          TrimLeft(comment).starts_with("SAFETY(")) {
        auto it = std::lower_bound(
            tokens.begin(), tokens.end(), block.target,
            [](const Token& t, size_t at) { return t.m_Span.m_Start < at; });
        if (it != tokens.end() && it->m_Span.m_Start == block.target &&
            it->m_Text == "unsafe" && std::next(it) != tokens.end() &&
            std::next(it)->m_Text == "{") {
          continue;
        }
      }
      const char* message = item == items.end()
                                ? "doc comment is not directly above an item"
                                : "item already has a doc comment";
      Diagnostic warning{"W0701", message, block.span, {}};
      warning.m_Location = source.Locate(block.span);
      warnings.push_back(std::move(warning));
      continue;
    }
    *item->second = block.span;
  }
  return warnings;
}

DocComment ParseDocComment(std::string_view text, Span span) {
  DocComment out;
  std::vector<std::string_view> body;
  std::vector<std::string_view> tag_lines;
  bool in_fence = false;
  auto finish_tag = [&] {
    if (!out.tags.empty()) {
      out.tags.back().text = Join(tag_lines);
    }
    tag_lines.clear();
  };
  size_t pos = span.m_Start;
  while (pos < span.m_End) {
    auto end = std::min(text.find('\n', pos), static_cast<size_t>(span.m_End));
    auto full = text.substr(pos, end - pos);
    auto raw = TrimLeft(full);
    size_t line_start = pos + (full.size() - raw.size());
    pos = end + 1;
    if (!raw.starts_with("///")) {
      continue;  // the whitespace between block lines
    }
    auto line = TrimRight(raw.substr(3));
    size_t offset = line_start + 3;
    if (line.starts_with(' ')) {
      line.remove_prefix(1);
      ++offset;
    }
    auto stripped = TrimLeft(line);
    if (stripped.starts_with("```")) {
      in_fence = !in_fence;
    }
    bool tag = !in_fence && stripped.size() > 1 && stripped[0] == '@' &&
               IsTagNameChar(stripped[1]);
    if (!tag) {
      (out.tags.empty() ? body : tag_lines).push_back(line);
      continue;
    }
    finish_tag();
    size_t name_end = 1;
    while (name_end < stripped.size() && IsTagNameChar(stripped[name_end])) {
      ++name_end;
    }
    DocTag next;
    next.name = std::string(stripped.substr(1, name_end - 1));
    size_t at = offset + static_cast<size_t>(line.size() - stripped.size());
    next.span = {at, at + stripped.size()};
    auto rest = TrimLeft(stripped.substr(name_end));
    if (next.name == "param" || next.name == "fails" || next.name == "see") {
      auto word_end = std::min(rest.find_first_of(" \t"), rest.size());
      next.argument = std::string(rest.substr(0, word_end));
      rest = TrimLeft(rest.substr(word_end));
    } else if (next.name == "example") {
      next.argument = std::string(rest);
      rest = {};
    }
    out.tags.push_back(std::move(next));
    tag_lines.push_back(rest);
  }
  finish_tag();
  out.body = Join(body);
  out.summary = SummaryOf(out.body);
  return out;
}

std::string_view FenceInfo(std::string_view line) {
  line = TrimLeft(line);
  if (!line.starts_with("```")) {
    return {};
  }
  const size_t info_at = line.find_first_not_of('`');
  return info_at == std::string_view::npos
             ? std::string_view()
             : TrimLeft(TrimRight(line.substr(info_at)));
}

bool AgniInfo(std::string_view info) {
  return info == "agni" || info.starts_with("agni ");
}

std::vector<DocExample> DocExamples(std::string_view text, Span span) {
  // stage: 0 = after `@example`, waiting for ```agni; 1 = in it; 2 = waiting
  // for ```output; 3 = in it; -1 = outside an example.
  std::vector<DocExample> out;
  std::vector<DocExample> pending;
  int stage = -1;
  bool in_fence = false;
  auto flush = [&] {
    if (stage >= 1) {
      out.push_back(std::move(pending.back()));
    }
    pending.clear();
    stage = -1;
  };
  size_t pos = span.m_Start;
  while (pos < span.m_End) {
    auto end = std::min(text.find('\n', pos), static_cast<size_t>(span.m_End));
    auto full = text.substr(pos, end - pos);
    auto raw = TrimLeft(full);
    size_t line_start = pos + (full.size() - raw.size());
    pos = end + 1;
    if (!raw.starts_with("///")) {
      continue;
    }
    auto line = TrimRight(raw.substr(3));
    if (line.starts_with(' ')) {
      line.remove_prefix(1);
    }
    auto stripped = TrimLeft(line);
    if (stripped.starts_with("```")) {
      in_fence = !in_fence;
      auto info = FenceInfo(stripped);
      if (stage == 0 && in_fence && AgniInfo(info)) {
        auto extra = TrimLeft(info.substr(4));
        auto& attrs = pending.back().attrs;
        attrs += attrs.empty() || extra.empty() ? "" : " ";
        attrs += extra;
        pending.back().fence = line_start;
        stage = 1;
      } else if (stage == 1 && !in_fence) {
        stage = 2;
      } else if (stage == 2 && in_fence && info == "output") {
        pending.back().output = "";
        stage = 3;
      } else if (stage == 3 && !in_fence) {
        flush();
      }
      continue;
    }
    if (!in_fence && stripped.size() > 1 && stripped[0] == '@' &&
        IsTagNameChar(stripped[1])) {
      flush();
      size_t name_end = 1;
      while (name_end < stripped.size() && IsTagNameChar(stripped[name_end])) {
        ++name_end;
      }
      if (stripped.substr(1, name_end - 1) == "example") {
        pending.push_back(
            {std::string(TrimLeft(stripped.substr(name_end))), "", {}, 0});
        stage = 0;
      }
      continue;
    }
    if (stage == 1) {
      pending.back().code += std::string(line) + "\n";
    } else if (stage == 3) {
      *pending.back().output += std::string(line) + "\n";
    }
  }
  flush();
  return out;
}

std::string SummaryOf(std::string_view body) {
  std::string out;
  for (size_t i = 0; i < body.size(); ++i) {
    char c = body[i];
    if (c == '\n') {
      if (i + 1 < body.size() && body[i + 1] == '\n') {
        break;  // paragraph end
      }
      out += ' ';
      continue;
    }
    out += c;
    if (c == '.' &&
        (i + 1 == body.size() || body[i + 1] == ' ' || body[i + 1] == '\n')) {
      break;
    }
  }
  return out;
}

}  // namespace Agni::doc
