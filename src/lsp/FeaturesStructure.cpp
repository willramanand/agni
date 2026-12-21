// textDocument/foldingRange and textDocument/selectionRange
// (history.md#editor-tooling-r3 R3b.7, D236): syntax only, from the tolerant
// text scan, so they answer on text that does not parse and never wait for an
// analysis.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "lsp/Bounds.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "lsp/TextScan.hpp"
#include "protocol/Json.hpp"
#include "source/Span.hpp"

namespace Agni::lsp {
using Agni::Protocol::Json;
namespace {
bool Blank(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
bool IdentifierChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_';
}
// The part of [start, end) without leading / trailing whitespace.
Span Trimmed(const std::string& text, size_t start, size_t end) {
  end = std::min(end, text.size());
  start = std::min(start, end);
  while (start < end && Blank(text[start])) {
    ++start;
  }
  while (end > start && Blank(text[end - 1])) {
    --end;
  }
  return {start, end};
}
// The maximal whitespace runs of a text, so trimming a span is two binary
// searches however long the whitespace is (a client can send a document that is
// one huge blank frame).
class BlankRuns {
 public:
  explicit BlankRuns(const std::string& text) : size_(text.size()) {
    for (size_t i = 0; i < text.size();) {
      if (!Blank(text[i])) {
        ++i;
        continue;
      }
      const auto start = i;
      while (i < text.size() && Blank(text[i])) {
        ++i;
      }
      runs_.push_back({start, i});
    }
  }
  // The part of [start, end) without leading / trailing whitespace; same result
  // as trimmed().
  Span Trimmed(size_t start, size_t end) const {
    end = std::min(end, size_);
    start = std::min(start, end);
    if (const auto* run = Covering(start); run != nullptr && start < end) {
      start = std::min(run->m_End, end);
    }
    if (end > start) {
      if (const auto* run = Covering(end - 1); run != nullptr) {
        end = std::max(run->m_Start, start);
      }
    }
    return {start, end};
  }

 private:
  // The run holding byte `at`, or null.
  const Span* Covering(size_t at) const {
    const auto it = std::upper_bound(
        runs_.begin(), runs_.end(), at,
        [](size_t value, const Span& run) { return value < run.m_Start; });
    if (it == runs_.begin() || (it - 1)->m_End <= at) {
      return nullptr;
    }
    return &*(it - 1);
  }
  size_t size_;
  std::vector<Span> runs_;
};
struct Fold {
  size_t start, end;
  const char* kind;  // null: a region
};
}  // namespace

Json Server::FoldingRanges(Document& document) {
  const auto& text = document.text;
  const LineIndex lines(text);
  const auto scan = ScanText(text);
  std::vector<Fold> folds;
  // Brackets that span lines. A closer that opens its own line stays visible.
  for (const auto& frame : scan.frames) {
    if (frame.end == TextScan::kUnclosed) {
      continue;
    }
    const auto first = lines.LineOf(frame.start);
    auto last = lines.LineOf(frame.end);
    if (last > first) {
      const auto begin = lines.LineStart(last);
      const auto content = text.find_first_not_of(" \t", begin);
      if (content == frame.end) {
        --last;
      }
      if (last > first) {
        folds.push_back({first, last, nullptr});
      }
    }
  }
  // Block comments, and runs of whole-line `//` comments (`///` docs included).
  std::optional<std::pair<size_t, size_t>>
      run;  // first / last line of the open run
  const auto flush = [&] {
    if (run && run->second > run->first) {
      folds.push_back({run->first, run->second, "comment"});
    }
    run.reset();
  };
  for (const auto& token : scan.tokens) {
    if (token.kind == ScanToken::kString) {
      continue;
    }
    const auto first = lines.LineOf(token.span.m_Start);
    if (token.kind == ScanToken::kBlockComment) {
      flush();
      const auto last =
          lines.LineOf(token.span.m_End > 0 ? token.span.m_End - 1 : 0);
      if (token.closed && last > first) {
        folds.push_back({first, last, "comment"});
      }
      continue;
    }
    const bool whole_line =
        text.find_first_not_of(" \t", lines.LineStart(first)) ==
        token.span.m_Start;
    if (!whole_line) {
      flush();
    } else if (run && first == run->second + 1) {
      run->second = first;
    } else {
      flush();
      run = {first, first};
    }
  }
  flush();
  // Consecutive `import` statements (only whitespace between them).
  for (size_t i = 0; i < scan.imports.size();) {
    size_t j = i;
    while (
        j + 1 < scan.imports.size() &&
        Trimmed(text, scan.imports[j].m_End, scan.imports[j + 1].m_Start).m_Start ==
            scan.imports[j + 1].m_Start) {
      ++j;
    }
    const auto first = lines.LineOf(scan.imports[i].m_Start);
    const auto last =
        lines.LineOf(std::max(scan.imports[j].m_Start, scan.imports[j].m_End - 1));
    if (last > first) {
      folds.push_back({first, last, "imports"});
    }
    i = j + 1;
  }
  // One fold per start line (the longest), in line order.
  std::sort(folds.begin(), folds.end(), [](const Fold& a, const Fold& b) {
    return a.start != b.start ? a.start < b.start : a.end > b.end;
  });
  // Json only for the first max_folding_ranges folds: the cap bounds the work
  // and memory, not just the response, so a million one-line folds never build
  // a million objects.
  auto result = Json::Array();
  size_t previous = SIZE_MAX, total = 0;
  for (const auto& fold : folds) {
    if (fold.start == previous) {
      continue;
    }
    previous = fold.start;
    if (++total > kMaxFoldingRanges) {
      continue;
    }
    auto item =
        Json::Object()
            .Set("startLine", Json::Number(static_cast<int64_t>(fold.start)))
            .Set("endLine", Json::Number(static_cast<int64_t>(fold.end)));
    if (fold.kind) {
      item.Set("kind", Json::String(fold.kind));
    }
    result.Push(std::move(item));
  }
  if (total > kMaxFoldingRanges) {
    ++stats_.truncated_responses;
    ShowMessage(2, "textDocument/foldingRange: " + std::to_string(total) +
                       " results, showing the first " +
                       std::to_string(kMaxFoldingRanges));
  }
  return result;
}

Json Server::SelectionRanges(Document& document, const Json& params) const {
  const auto& text = document.text;
  const LineIndex lines(text);
  std::vector<size_t> offsets;
  for (const auto& position : params.Get("positions")->Items()) {
    // Positions were validated; a past-the-end one clamps to the text end,
    // never to 0.
    offsets.push_back(std::min(
        lines.Offset(&position, utf8_).value_or(text.size()), text.size()));
  }
  auto sorted = offsets;
  std::sort(sorted.begin(), sorted.end());
  const auto scan = ScanText(text, sorted);
  const BlankRuns blanks(text);
  auto result = Json::Array();
  for (const auto offset : offsets) {
    const auto rank = static_cast<size_t>(
        std::lower_bound(sorted.begin(), sorted.end(), offset) -
        sorted.begin());
    std::vector<Span> chain;
    // Each level must hold the one before it, and a level may not repeat.
    const auto push = [&](size_t start, size_t end, bool last_level = false) {
      if (start > end ||
          chain.size() + (last_level ? 0 : 1) >= kMaxSelectionLevels) {
        return;
      }
      if (!chain.empty()) {
        const auto& inner = chain.back();
        if (start > inner.m_Start || end < inner.m_End ||
            (start == inner.m_Start && end == inner.m_End)) {
          return;
        }
      }
      chain.push_back({start, end});
    };
    // The text literal / comment under the cursor, else the word (empty: the
    // cursor itself).
    if (const auto* token = scan.TokenAt(offset)) {
      size_t from = offset, to = offset;
      while (from > 0 && IdentifierChar(text[from - 1])) {
        --from;
      }
      while (to < token->span.m_End && IdentifierChar(text[to])) {
        ++to;
      }
      push(from, to);
      if (token->kind == ScanToken::kString && token->closed) {
        push(token->span.m_Start + 1, token->span.m_End - 1);
      }
      push(token->span.m_Start, token->span.m_End);
    } else {
      size_t from = offset, to = offset;
      while (from > 0 && IdentifierChar(text[from - 1])) {
        --from;
      }
      while (to < text.size() && IdentifierChar(text[to])) {
        ++to;
      }
      push(from, to);
    }
    // Frames, innermost out: the segment (statement / argument / field) holding
    // the cursor, the text between the brackets, then the brackets themselves.
    const auto climb = [&](int32_t frame_id) {
      const bool document_level = frame_id < 0;
      const auto cuts = scan.Cuts(frame_id);
      const auto here = std::lower_bound(
          cuts.begin(), cuts.end(), offset,
          [](const ScanCut& cut, size_t at) { return cut.end < at; });
      const auto index = static_cast<size_t>(here - cuts.begin());
      size_t open = 0, close = text.size();
      if (!document_level) {
        const auto& frame = scan.frames[static_cast<size_t>(frame_id)];
        open = frame.start + 1;
        close = frame.end == TextScan::kUnclosed ? text.size() : frame.end;
      }
      const auto begin =
          index > 0 ? std::max<size_t>(cuts[index - 1].next, open) : open;
      const auto end = index < cuts.size()
                           ? std::min<size_t>(cuts[index].end, close)
                           : close;
      const auto segment = blanks.Trimmed(begin, end);
      push(segment.m_Start, segment.m_End);
      if (!document_level) {
        const auto inner = blanks.Trimmed(open, close);
        push(inner.m_Start, inner.m_End);
        const auto& frame = scan.frames[static_cast<size_t>(frame_id)];
        push(frame.start,
             frame.end == TextScan::kUnclosed ? text.size() : frame.end + 1);
      }
    };
    // Once only the whole-document level is left to add, more frames cannot add
    // a level: stop, so a deep unclosed stack costs positions x levels, not
    // positions x depth.
    for (auto frame = scan.innermost[rank];
         frame >= -1 && chain.size() + 1 < kMaxSelectionLevels;) {
      climb(frame);
      frame = frame < 0 ? -2 : scan.frames[static_cast<size_t>(frame)].parent;
    }
    push(0, text.size(), true);
    // Nested objects, outermost level first.
    Json parent;
    for (auto level = chain.rbegin(); level != chain.rend(); ++level) {
      auto node = Json::Object().Set("range", lines.Range(*level, utf8_));
      if (!parent.IsNull()) {
        node.Set("parent", std::move(parent));
      }
      parent = std::move(node);
    }
    result.Push(std::move(parent));
  }
  return result;
}
}  // namespace Agni::lsp
