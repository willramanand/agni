#include "lsp/ActionsInternal.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "lsp/documents.h"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Unit.hpp"
#include "sema/ReceiverView.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Token.hpp"

namespace Agni::lsp {

void EmitWarningActions(const ActionSink& sink, const Analysis& analysis,
                        size_t from, size_t to) {
  const auto& source = *analysis.source;
  const auto& text = source.m_Text;
  // Doc-check warnings of the open file (D347, D377): W0701 turns the stray
  // `///` block into plain `//` comments; a tag the check rejects (W0703
  // @returns on nothing, W0707 unknown tag, E0702 bad @param) is removed with
  // its continuation lines (the `///` lines up to the next tag or the block
  // end, as the doc parser groups them).
  const auto line_start = [&](size_t at) {
    while (at > 0 && text[at - 1] != '\n') {
      --at;
    }
    return at;
  };
  const auto first_non_blank = [&](size_t at) {
    while (at < text.size() && (text[at] == ' ' || text[at] == '\t')) {
      ++at;
    }
    return at;
  };
  for (const auto& warning : source.m_Warnings) {
    const auto span = warning.m_Span;
    if (span.m_End < from || span.m_Start > to || span.m_End > text.size() ||
        span.m_Start >= span.m_End) {
      continue;
    }
    if (warning.m_Code == "W0920" && warning.m_Fix) {
      sink.emit("Rewrite as a range `for`", source.m_Path, text,
                {{span, *warning.m_Fix}}, true);
    } else if (warning.m_Code == "W0921" && warning.m_Fix) {
      sink.emit("Remove redundant cast", source.m_Path, text,
                {{span, *warning.m_Fix}}, true);
    } else if (warning.m_Code == "W0923" && warning.m_Fix) {
      sink.emit("Prefix unused variable with '_'", source.m_Path, text,
                {{span, *warning.m_Fix}}, true);
    } else if (warning.m_Code == "W0924" && warning.m_Fix) {
      sink.emit("Prefix unused parameter with '_'", source.m_Path, text,
                {{span, *warning.m_Fix}}, true);
    } else if (warning.m_Code == "W0929" && warning.m_Fix) {
      sink.emit("Narrow receiver view", source.m_Path, text,
                {{span, *warning.m_Fix}}, true);
    } else if (warning.m_Code == "W0922" && warning.m_Fix) {
      // Include the line break only when the edit removes the whole line.
      auto removed = warning.EditRange(span);
      const auto start = line_start(removed.m_Start);
      auto end = removed.m_End;
      while (end < text.size() &&
             (text[end] == ' ' || text[end] == '\t' || text[end] == '\r')) {
        ++end;
      }
      if (first_non_blank(start) == removed.m_Start &&
          (end == text.size() || text[end] == '\n')) {
        removed = {start, end == text.size() ? end : end + 1};
      }
      sink.emit("Remove unused import", source.m_Path, text,
                {{removed, *warning.m_Fix}}, true);
    } else if (warning.m_Code == "W0701") {
      std::vector<std::pair<Span, std::string>> edits;
      for (auto at = span.m_Start; at < span.m_End;) {
        const auto mark = first_non_blank(at);
        if (text.compare(mark, 3, "///") == 0) {
          edits.push_back({Span{mark, mark + 3}, "//"});
        }
        const auto next = text.find('\n', mark);
        if (next == std::string::npos) {
          break;
        }
        at = next + 1;
      }
      if (!edits.empty()) {
        sink.emit("Make it a plain comment", source.m_Path, text,
                  std::move(edits), true);
      }
    } else if (warning.m_Code == "W0703" || warning.m_Code == "W0707" ||
               warning.m_Code == "E0702") {
      const auto start = line_start(span.m_Start);
      const auto own = first_non_blank(start);
      if (text.compare(own, 3, "///") != 0) {
        continue;  // a tag not at the start of its doc line: leave it
      }
      auto end = text.find('\n', span.m_Start);
      end = end == std::string::npos ? text.size() : end + 1;
      bool fence = false;
      while (end < text.size()) {
        const auto mark = first_non_blank(end);
        if (text.compare(mark, 3, "///") != 0) {
          break;  // the block ends
        }
        auto rest = first_non_blank(mark + 3);
        if (text.compare(rest, 3, "```") == 0) {
          fence = !fence;
        }
        if (!fence && rest + 1 < text.size() && text[rest] == '@' &&
            std::isalpha(static_cast<unsigned char>(text[rest + 1]))) {
          break;  // the next tag
        }
        const auto next = text.find('\n', mark);
        end = next == std::string::npos ? text.size() : next + 1;
      }
      const auto tag_end = text.find_first_of(" \t\r\n", span.m_Start);
      const auto tag =
          text.substr(span.m_Start, std::min(tag_end, span.m_End) - span.m_Start);
      sink.emit("Remove the " + tag + " tag", source.m_Path, text,
                {{Span{start, end}, ""}}, true);
    }
  }
}

void EmitReceiverViewActions(const ActionSink& sink, const Analysis& analysis,
                             const Unit& root, size_t from, size_t to) {
  if (!analysis.program || analysis.layout.m_Tokens.empty()) {
    return;
  }
  const auto& source = *analysis.source;
  const auto& text = source.m_Text;
  const auto& lexed = analysis.layout.m_Tokens;
  for (const auto& f : root.m_Module.m_Functions) {
    if (!f.m_PublicSymbol || f.m_ReceiverViewWritten ||
        !f.m_InferredReceiverView.m_Active || f.m_Parameters.empty() ||
        f.m_Span.m_Start >= f.m_Span.m_End) {
      continue;
    }
    const size_t header_end = f.m_Body ? f.m_Body->m_Span.m_Start : f.m_Span.m_End;
    if (to < f.m_Span.m_Start || from > header_end) {
      continue;
    }
    const size_t search_from = f.m_Parameters[0].m_Span.m_End;
    auto it = std::partition_point(
        lexed.begin(), lexed.end(),
        [&](const Agni::Token& t) { return t.m_Span.m_Start < search_from; });
    if (it == lexed.end() || it->m_Text != ":") {
      continue;
    }
    ++it;
    size_t depth = 0;
    std::optional<size_t> insert_at;
    for (; it != lexed.end() && it->m_Span.m_Start < header_end; ++it) {
      if (depth == 0 && (it->m_Text == "," || it->m_Text == ")")) {
        break;
      }
      if (it->m_Text == "(" || it->m_Text == "[" || it->m_Text == "<") {
        ++depth;
      } else if (it->m_Text == ")" || it->m_Text == "]") {
        if (depth > 0) {
          --depth;
        }
      } else if (!it->m_Text.empty() && it->m_Text[0] == '>') {
        for (char c : it->m_Text) {
          if (c == '>' && depth > 0) {
            --depth;
          } else {
            break;
          }
        }
      }
      insert_at = it->m_Span.m_End;
    }
    if (!insert_at || *insert_at > text.size()) {
      continue;
    }
    const std::string suffix =
        format_receiver_view(*analysis.program, f, f.m_InferredReceiverView);
    if (!suffix.empty()) {
      sink.emit("Write inferred receiver view", source.m_Path, text,
                {{Span{*insert_at, *insert_at}, suffix}}, false);
    }
  }
}

}  // namespace Agni::lsp
