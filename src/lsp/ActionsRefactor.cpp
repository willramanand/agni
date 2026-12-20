#include "lsp/ActionsInternal.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "lsp/documents.h"
#include "model/ast.h"
#include "model/function.h"
#include "model/unit.h"
#include "sema/receiver_view.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/token.h"

namespace Agni::lsp {

void EmitWarningActions(const ActionSink& sink, const Analysis& analysis,
                        size_t from, size_t to) {
  const auto& source = *analysis.source;
  const auto& text = source.text;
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
  for (const auto& warning : source.warnings) {
    const auto span = warning.span;
    if (span.end < from || span.start > to || span.end > text.size() ||
        span.start >= span.end) {
      continue;
    }
    if (warning.code == "W0920" && warning.fix) {
      sink.emit("Rewrite as a range `for`", source.path, text,
                {{span, *warning.fix}}, true);
    } else if (warning.code == "W0921" && warning.fix) {
      sink.emit("Remove redundant cast", source.path, text,
                {{span, *warning.fix}}, true);
    } else if (warning.code == "W0923" && warning.fix) {
      sink.emit("Prefix unused variable with '_'", source.path, text,
                {{span, *warning.fix}}, true);
    } else if (warning.code == "W0924" && warning.fix) {
      sink.emit("Prefix unused parameter with '_'", source.path, text,
                {{span, *warning.fix}}, true);
    } else if (warning.code == "W0929" && warning.fix) {
      sink.emit("Narrow receiver view", source.path, text,
                {{span, *warning.fix}}, true);
    } else if (warning.code == "W0922" && warning.fix) {
      // Include the line break only when the edit removes the whole line.
      auto removed = warning.edit_range(span);
      const auto start = line_start(removed.start);
      auto end = removed.end;
      while (end < text.size() &&
             (text[end] == ' ' || text[end] == '\t' || text[end] == '\r')) {
        ++end;
      }
      if (first_non_blank(start) == removed.start &&
          (end == text.size() || text[end] == '\n')) {
        removed = {start, end == text.size() ? end : end + 1};
      }
      sink.emit("Remove unused import", source.path, text,
                {{removed, *warning.fix}}, true);
    } else if (warning.code == "W0701") {
      std::vector<std::pair<Span, std::string>> edits;
      for (auto at = span.start; at < span.end;) {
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
        sink.emit("Make it a plain comment", source.path, text,
                  std::move(edits), true);
      }
    } else if (warning.code == "W0703" || warning.code == "W0707" ||
               warning.code == "E0702") {
      const auto start = line_start(span.start);
      const auto own = first_non_blank(start);
      if (text.compare(own, 3, "///") != 0) {
        continue;  // a tag not at the start of its doc line: leave it
      }
      auto end = text.find('\n', span.start);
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
      const auto tag_end = text.find_first_of(" \t\r\n", span.start);
      const auto tag =
          text.substr(span.start, std::min(tag_end, span.end) - span.start);
      sink.emit("Remove the " + tag + " tag", source.path, text,
                {{Span{start, end}, ""}}, true);
    }
  }
}

void EmitReceiverViewActions(const ActionSink& sink, const Analysis& analysis,
                             const Unit& root, size_t from, size_t to) {
  if (!analysis.program || analysis.layout.tokens.empty()) {
    return;
  }
  const auto& source = *analysis.source;
  const auto& text = source.text;
  const auto& lexed = analysis.layout.tokens;
  for (const auto& f : root.module.functions) {
    if (!f.public_symbol || f.receiver_view_written ||
        !f.inferred_receiver_view.active || f.parameters.empty() ||
        f.span.start >= f.span.end) {
      continue;
    }
    const size_t header_end = f.body ? f.body->span.start : f.span.end;
    if (to < f.span.start || from > header_end) {
      continue;
    }
    const size_t search_from = f.parameters[0].span.end;
    auto it = std::partition_point(
        lexed.begin(), lexed.end(),
        [&](const Agni::Token& t) { return t.span.start < search_from; });
    if (it == lexed.end() || it->text != ":") {
      continue;
    }
    ++it;
    size_t depth = 0;
    std::optional<size_t> insert_at;
    for (; it != lexed.end() && it->span.start < header_end; ++it) {
      if (depth == 0 && (it->text == "," || it->text == ")")) {
        break;
      }
      if (it->text == "(" || it->text == "[" || it->text == "<") {
        ++depth;
      } else if (it->text == ")" || it->text == "]") {
        if (depth > 0) {
          --depth;
        }
      } else if (!it->text.empty() && it->text[0] == '>') {
        for (char c : it->text) {
          if (c == '>' && depth > 0) {
            --depth;
          } else {
            break;
          }
        }
      }
      insert_at = it->span.end;
    }
    if (!insert_at || *insert_at > text.size()) {
      continue;
    }
    const std::string suffix =
        format_receiver_view(*analysis.program, f, f.inferred_receiver_view);
    if (!suffix.empty()) {
      sink.emit("Write inferred receiver view", source.path, text,
                {{Span{*insert_at, *insert_at}, suffix}}, false);
    }
  }
}

}  // namespace Agni::lsp
