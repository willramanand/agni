#include "lsp/Docs.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

#include "doc/DocComment.hpp"
#include "doc/Editor.hpp"
#include "lsp/Bounds.hpp"
#include "source/Span.hpp"

namespace Agni::lsp {
namespace {
// Annotation lines skipped between a doc block and its declaration: bounded
// work per request (a declaration under more stacked annotations shows no docs,
// never a wrong block).
constexpr size_t kMaxAnnotationLines = 64;
}  // namespace
const Docs::Entry& Docs::LookupEntry(const std::string& text,
                                     Span declaration) {
  auto [lines, fresh] = starts_.try_emplace(&text);
  auto& begin = lines->second;
  if (fresh) {
    begin.push_back(0);
    for (size_t i = 0; i < text.size(); ++i) {
      if (text[i] == '\n') {
        begin.push_back(i + 1);
      }
    }
  }
  const auto line = static_cast<size_t>(
      std::upper_bound(begin.begin(), begin.end(),
                       std::min(declaration.m_Start, text.size())) -
      begin.begin() - 1);
  auto [at, inserted] = found_.try_emplace({&text, line});
  if (!inserted) {
    return at->second;
  }
  // sv-std3: annotation lines (`@runtime::lang_item(..)`, `@target::os(..)`)
  // between the block and the declaration belong to the declaration; the block
  // sits above them.
  size_t anchor = line;
  for (size_t skipped = 0; anchor > 0 && skipped < kMaxAnnotationLines;
       ++skipped) {
    std::string_view content(text.data() + begin[anchor - 1],
                             begin[anchor] - begin[anchor - 1]);
    const auto first = content.find_first_not_of(" \t");
    if (first == std::string_view::npos || content[first] != '@') {
      break;
    }
    --anchor;
  }
  // The `///` lines directly above, upward until a non-doc line or the byte
  // budget.
  size_t top = anchor;
  size_t bytes = 0;
  for (size_t above = anchor; above-- > 0 && bytes <= kMaxCompletionDocBytes;) {
    std::string_view content(text.data() + begin[above],
                             begin[above + 1] - begin[above]);
    auto first = content.find_first_not_of(" \t");
    // `////` is a plain comment (doc_comment.cpp), not documentation.
    if (first == std::string_view::npos || content.substr(first, 3) != "///" ||
        content.substr(first, 4) == "////") {
      break;
    }
    bytes += std::min(content.size() - first, kMaxCompletionDocBytes + 1);
    top = above;
  }
  auto& result = at->second;
  if (top == anchor) {
    return result;
  }
  // c-debt-batch8: the line scan caps the count, not the lines: one huge `///`
  // line would still be copied whole by parse_doc_comment. Parse a bounded copy
  // of the block with each line clipped to the budget (on a UTF-8 boundary), so
  // the lines below a huge one (`@param` tags) survive. The copy is at most ~2x
  // the budget; a clipped block always ends in "...". DocTag spans point into
  // the copy; no Docs consumer reads them.
  std::string block;
  bool cut_block = false;
  for (size_t above = top; above < anchor; ++above) {
    std::string_view content(text.data() + begin[above],
                             begin[above + 1] - begin[above]);
    content.remove_prefix(content.find_first_not_of(" \t"));
    while (!content.empty() &&
           (content.back() == '\n' || content.back() == '\r')) {
      content.remove_suffix(1);
    }
    if (content.size() > kMaxCompletionDocBytes + 1) {
      size_t cut = kMaxCompletionDocBytes + 1;
      while (cut > 0 &&
             (static_cast<unsigned char>(content[cut]) & 0xc0) == 0x80) {
        --cut;
      }
      content = content.substr(0, cut);
      cut_block = true;
    }
    block += content;
    block += '\n';
  }
  result.comment = Doc::ParseDocComment(block, {0, block.size()});
  result.markdown = Doc::EditorMarkdown(result.comment);
  if (cut_block && result.markdown.size() <= kMaxCompletionDocBytes) {
    result.markdown += "...";
  } else if (result.markdown.size() > kMaxCompletionDocBytes) {
    size_t cut = kMaxCompletionDocBytes;
    while (cut > 0 &&
           (static_cast<unsigned char>(result.markdown[cut]) & 0xc0) == 0x80) {
      --cut;
    }
    result.markdown.resize(cut);
    result.markdown += "...";
  }
  return result;
}
}  // namespace Agni::lsp
