#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "analysis/resolution.h"
#include "diagnostics/stop.h"
#include "lsp/documents.h"
#include "lsp/server.h"
#include "lsp/systems.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "source/span.h"
#include "syntax/lexer.h"
#include "syntax/literals.h"
#include "syntax/token.h"

namespace crux::lsp {
namespace {

// The checker folds a constant `$"..."` in place to one text literal (D607)
// keeping the literal's span; nullptr when it did not (runtime hole: E0901) or
// the literal sits inside an outer interpolation that folded first (its
// operands are gone). Iterative: bodies nest deeply.
const Expr* FoldedText(const Module& module, Span span) {
  std::vector<const Expr*> exprs;
  std::vector<const Stmt*> stmts;
  for (const auto& function : module.functions) {
    if (function.body) {
      stmts.push_back(function.body.get());
    }
  }
  for (const auto& constant : module.constants) {
    if (constant.expr) {
      exprs.push_back(constant.expr.get());
    }
  }
  for (const auto& global : module.globals) {
    if (global.initializer) {
      exprs.push_back(global.initializer.get());
    }
  }
  while (!exprs.empty() || !stmts.empty()) {
    if (!stmts.empty()) {
      const auto* stmt = stmts.back();
      stmts.pop_back();
      for (const auto* e : {&stmt->expr, &stmt->condition, &stmt->place}) {
        if (*e) {
          exprs.push_back(e->get());
        }
      }
      for (const auto& child : stmt->statements) {
        if (child) {
          stmts.push_back(child.get());
        }
      }
      for (const auto* s :
           {&stmt->body, &stmt->otherwise, &stmt->init, &stmt->increment}) {
        if (*s) {
          stmts.push_back(s->get());
        }
      }
      continue;
    }
    const auto* e = exprs.back();
    exprs.pop_back();
    // The text segments and joins of one literal all carry its span: the
    // outermost node (seen first) decides; an unfolded join means a runtime
    // hole.
    if (e->span.start == span.start && e->span.end == span.end) {
      if (e->kind == Expr::Integer && e->literal == Expr::Literal::Text) {
        return e;
      }
      if (e->kind == Expr::Binary && e->interpolation) {
        return nullptr;
      }
    }
    for (const auto& arg : e->args) {
      if (arg) {
        exprs.push_back(arg.get());
      }
    }
    for (const auto& arm : e->arms) {
      if (arm && arm->guard) {
        exprs.push_back(arm->guard.get());
      }
      if (arm && arm->expr) {
        exprs.push_back(arm->expr.get());
      }
      if (arm && arm->body) {
        stmts.push_back(arm->body.get());
      }
    }
  }
  return nullptr;
}

// Every checked expression of `module` (bodies, constants, globals, module
// static_asserts), outer before inner. Iterative: bodies nest deeply.
void EachExpr(const Module& module,
              const std::function<void(const Expr&)>& visit) {
  std::vector<const Expr*> exprs;
  std::vector<const Stmt*> stmts;
  for (const auto& function : module.functions) {
    if (function.body) {
      stmts.push_back(function.body.get());
    }
  }
  for (const auto& constant : module.constants) {
    if (constant.expr) {
      exprs.push_back(constant.expr.get());
    }
  }
  for (const auto& global : module.globals) {
    if (global.initializer) {
      exprs.push_back(global.initializer.get());
    }
  }
  for (const auto& assertion : module.static_asserts) {
    if (assertion.expr) {
      exprs.push_back(assertion.expr.get());
    }
  }
  while (!exprs.empty() || !stmts.empty()) {
    if (!stmts.empty()) {
      const auto* stmt = stmts.back();
      stmts.pop_back();
      for (const auto* e : {&stmt->expr, &stmt->condition, &stmt->place}) {
        if (*e) {
          exprs.push_back(e->get());
        }
      }
      for (const auto& child : stmt->statements) {
        if (child) {
          stmts.push_back(child.get());
        }
      }
      for (const auto* s :
           {&stmt->body, &stmt->otherwise, &stmt->init, &stmt->increment}) {
        if (*s) {
          stmts.push_back(s->get());
        }
      }
      continue;
    }
    const auto* e = exprs.back();
    exprs.pop_back();
    visit(*e);
    for (const auto& arg : e->args) {
      if (arg) {
        exprs.push_back(arg.get());
      }
    }
    for (const auto& arm : e->arms) {
      if (arm && arm->guard) {
        exprs.push_back(arm->guard.get());
      }
      if (arm && arm->expr) {
        exprs.push_back(arm->expr.get());
      }
      if (arm && arm->body) {
        stmts.push_back(arm->body.get());
      }
    }
  }
}

// A folded value as one short quoted line: escapes for quotes / backslashes /
// controls, cut on a UTF-8 boundary past 77 bytes.
std::string QuotedValue(const std::string& value) {
  std::string out = "\"";
  size_t i = 0;
  for (; i < value.size() && out.size() < 78; ++i) {
    const auto c = static_cast<unsigned char>(value[i]);
    if (c == '"' || c == '\\') {
      out += '\\';
      out += static_cast<char>(c);
    } else if (c == '\n') {
      out += "\\n";
    } else if (c == '\r') {
      out += "\\r";
    } else if (c == '\t') {
      out += "\\t";
    } else if (c < 0x20 || c == 0x7f) {
      char hex[16];
      std::snprintf(hex, sizeof hex, "\\u{%X}", static_cast<unsigned>(c));
      out += hex;
    } else {
      out += static_cast<char>(c);
    }
  }
  while (i < value.size() &&
         (static_cast<unsigned char>(value[i]) & 0xc0) == 0x80) {
    out += value[i++];  // finish the scalar the cut stopped inside
  }
  return out + (i < value.size() ? "...\"" : "\"");
}

}  // namespace

// D262: `new T`: the cursor on the `new` keyword answers with what the
// allocation owns.
std::optional<std::pair<Span, std::string>> Server::NewSite(Analysis& analysis,
                                                            size_t offset) {
  // Parser tokens, not a text scan: `new` inside a comment or string is no
  // allocation.
  const auto& tokens = analysis.layout.tokens;
  // The token holding the offset; a token ending exactly there (`take(` before
  // `new`) is only the neighbour, so it counts when no token starts at or after
  // the offset.
  auto at = std::partition_point(
      tokens.begin(), tokens.end(),
      [&](const Token& token) { return token.span.end <= offset; });
  if ((at == tokens.end() || at->span.start > offset) && at != tokens.begin()) {
    --at;
  }
  if (at == tokens.end() || at->kind != Token::kWord || at->text != "new" ||
      at->span.start > offset || at->span.end < offset) {
    return std::nullopt;
  }
  const auto start = at->span.start, end = at->span.end;
  // The checker records no link for the type of a `new`: resolve the spelled
  // path from the root.
  std::string name, spelled;  // spelled: as written (`mod::T`, c-debt-batch10)
  // Words joined by `::`: step over each `::` to the next word.
  for (++at; at != tokens.end() && at->kind == Token::kWord; at += 2) {
    name += at->text;
    spelled += at->text;
    if (at + 1 == tokens.end() || at[1].text != "::") {
      break;
    }
    name += '.';
    spelled += "::";
  }
  if (name.empty() || !analysis.program || analysis.program->units.empty()) {
    return std::nullopt;
  }
  const auto found = resolve_type_reference(*analysis.program, 0, name);
  if (!found) {
    return std::nullopt;
  }
  auto note = NewAllocation(analysis, *found, spelled);
  if (note.empty()) {
    return std::nullopt;
  }
  return std::make_pair(Span{start, end}, std::move(note));
}

// R2 literals (no symbol, so no checker link): a char / byte literal answers
// with its type and scalar (`U+0041`), a text literal with `StringView` and its
// decoded byte length. The token is decoded by the lexer's own helpers on a
// scratch Source, so escapes read exactly as compiled; a malformed literal
// (E0008 / E0007) has no hover beyond its diagnostic.
std::optional<std::pair<Span, std::string>> Server::LiteralSite(
    Analysis& analysis, size_t offset) {
  const auto& tokens = analysis.layout.tokens;
  auto found = std::partition_point(
      tokens.begin(), tokens.end(),
      [&](const Token& token) { return token.span.end <= offset; });
  if (found == tokens.end() || found->span.start > offset ||
      (found->kind != Token::kChar && found->kind != Token::kText)) {
    return std::nullopt;
  }
  // Inside a `$"` hole (c-lsp-interp): the literal under the cursor in the hole
  // expression, nested `$"` read by span (its token keeps only the opener,
  // r2-7-end); hole code that is no literal and no symbol has no hover. The
  // braces belong to the outer literal.
  Token chosen = *found;
  if (chosen.kind == Token::kText && chosen.text.starts_with('$')) {
    Source scan;
    scan.text = analysis.source->text;
    try {
      for (;;) {
        const auto holes = InterpolationHoles(scan, chosen.span.start);
        const auto hole = std::find_if(
            holes.begin(), holes.end(),
            [&](const auto& h) { return h.open < offset && offset < h.close; });
        if (hole == holes.end()) {
          break;
        }
        const auto inner =
            LexInterpolationHole(scan, hole->open + 1, hole->split);
        const auto part =
            std::find_if(inner.begin(), inner.end(), [&](const Token& t) {
              return t.kind != Token::kEnd && t.span.start <= offset &&
                     offset < t.span.end;
            });
        if (part == inner.end() ||
            (part->kind != Token::kText && part->kind != Token::kChar)) {
          return std::nullopt;
        }
        chosen = Token{scan.text.substr(part->span.start,
                                        part->span.end - part->span.start),
                       part->span, part->kind};
        if (!chosen.text.starts_with('$')) {
          break;
        }
      }
    } catch (const Stop&) {
      return std::nullopt;
    }
  }
  const Token* at = &chosen;
  Source scratch;
  scratch.text = at->text;
  std::string code, note;
  try {
    if (at->kind == Token::kChar) {
      size_t cursor = 0;
      const auto scalar = ScanCharLiteral(scratch, cursor);
      char hex[16];
      if (at->text.front() == 'b') {
        std::snprintf(hex, sizeof hex, "0x%02X", static_cast<unsigned>(scalar));
        code = at->text + ": u8";
        note = "Byte value " + std::to_string(scalar) + " (" + hex + ").";
      } else {
        std::snprintf(hex, sizeof hex, "U+%04X", static_cast<unsigned>(scalar));
        code = at->text + ": char";
        note = std::string("Unicode scalar ") + hex + " (" +
               std::to_string(scalar) + ").";
      }
    } else {
      // `$"` / `$"""` interpolated text: decode_text does not read holes, so no
      // byte count; constant holes fold to one static literal (D607), runtime
      // ones are E0901.
      const bool interpolated = at->text.front() == '$';
      // R6a.9g: `b"..."` byte strings hover as `Slice<u8>` with their byte
      // count.
      const bool byte_string = at->text.starts_with("b\"");
      const size_t prefix = interpolated || byte_string ? 1 : 0;
      const Token whole{at->text, {0, at->text.size()}, Token::kText};
      const auto bytes = interpolated  ? std::string()
                         : byte_string ? DecodeByteText(scratch, whole)
                                       : DecodeText(scratch, whole);
      // Long literals are cut (on a UTF-8 boundary, never inside an escape such
      // as
      // `\u{1F600}`) so the hover stays one short line.
      // Raw `"""` text (D561) has no escapes: a `\` there is one plain byte
      // (c-debt-batch2).
      const bool raw = at->text.compare(prefix, 3, "\"\"\"") == 0;
      size_t cut = at->text.size();
      if (cut > 80) {
        cut = 77;
        while (cut > 0 &&
               (static_cast<unsigned char>(at->text[cut]) & 0xc0) == 0x80) {
          --cut;
        }
        for (size_t i = 0; i < cut && !raw; ++i) {
          if (at->text[i] != '\\') {
            continue;
          }
          size_t end = i + 2;  // `\n`, `\\`, `\"` ...
          if (i + 1 < at->text.size() && at->text[i + 1] == 'x') {
            end = i + 4;  // `\xNN`
          }
          if (i + 1 < at->text.size() && at->text[i + 1] == 'u') {
            const auto close = at->text.find('}', i);
            end = close == std::string::npos ? at->text.size() : close + 1;
          }
          if (end > cut) {
            cut = i;
            break;
          }
          i = end - 1;
        }
      }
      // Raw `"""` text (D561): its opening run + first line, so a multi-line
      // literal stays one short line too.
      if (raw) {
        const auto run =
            std::min(at->text.find_first_not_of('"', prefix) - prefix,
                     (at->text.size() - prefix) / 2);
        const auto newline = at->text.find('\n');
        cut = std::min(
            {cut, newline == std::string::npos ? at->text.size() : newline});
        while (cut > 0 &&
               (at->text[cut - 1] == '\r' || at->text[cut - 1] == ' ')) {
          --cut;
        }
        code = cut < at->text.size()
                   ? at->text.substr(0, cut) + "..." + std::string(run, '"')
                   : at->text;
      } else {
        code = cut < at->text.size() ? at->text.substr(0, cut) + "...\""
                                     : at->text;
      }
      code += byte_string ? ": Slice<u8>" : ": StringView";
      const Expr* folded =
          interpolated && analysis.program && !analysis.program->units.empty()
              ? FoldedText(analysis.program->units[0]->module, at->span)
              : nullptr;
      if (folded) {
        // In a code block: the value may hold backticks (a fence closes only at
        // a line start, and the quoted line starts with `"`).
        note = std::string("Interpolated text") + (raw ? " (raw)" : "") +
               ", folded: byte_len " + std::to_string(folded->text.size()) +
               " (UTF-8, static).\n\n```agni\n" + QuotedValue(folded->text) +
               "\n```";
      } else if (interpolated) {
        note = std::string("Interpolated text") + (raw ? " (raw)" : "") +
               ": constant holes fold to one static literal; runtime holes "
               "need a handler "
               "target such as "
               "`buf.try_write`.";
      } else if (byte_string) {
        note = "len " + std::to_string(bytes.size()) + " (bytes, static).";
      } else {
        note = "byte_len " + std::to_string(bytes.size()) +
               (raw ? " (UTF-8, static, raw)." : " (UTF-8, static).");
      }
    }
  } catch (const Stop&) {
    return std::nullopt;
  }
  return std::make_pair(at->span, "```agni\n" + code + "\n```\n\n" + note);
}

// c-static-assert-ed3: `memory::size_of<T>()` / `align_of<T>()` /
// `offset_of<T>(.f)` hover the usize the checker folded for the current target
// (one layout walker, D666); `static_assert` hovers that its condition held (a
// failing one shows its E0835 diagnostic instead).
std::optional<std::pair<Span, std::string>> Server::LayoutSite(
    Analysis& analysis, size_t offset) {
  if (!analysis.program || analysis.program->units.empty()) {
    return std::nullopt;
  }
  const auto& tokens = analysis.layout.tokens;
  const auto at = std::partition_point(
      tokens.begin(), tokens.end(),
      [&](const Token& token) { return token.span.end <= offset; });
  if (at == tokens.end() || at->span.start > offset ||
      at->kind != Token::kWord) {
    return std::nullopt;
  }
  const auto& word = at->text;
  const bool assertion = word == "static_assert";
  if (!assertion && word != "size_of" && word != "align_of" &&
      word != "offset_of") {
    return std::nullopt;
  }
  const Expr* best = nullptr;
  EachExpr(analysis.program->units[0]->module, [&](const Expr& e) {
    if (e.span.start > at->span.start || e.span.end < at->span.end ||
        (best &&
         best->span.end - best->span.start <= e.span.end - e.span.start)) {
      return;
    }
    // The checker tags each folded query (layout_query): offset_of becomes an
    // Integer (args gone); size_of / align_of stay a PointerMethod (a generic
    // `T` is answered per instance, no constant); a held assertion = `true`.
    const bool match =
        assertion ? e.kind == Expr::Boolean && e.span.start == at->span.start
        : word == "offset_of"
            ? e.layout_query && e.kind == Expr::Integer
            : e.layout_query && e.kind == Expr::PointerMethod && e.text == word;
    if (match) {
      best = &e;
    }
  });
  if (!best) {
    return std::nullopt;
  }
  const auto& text = analysis.source->text;
  auto code = text.substr(best->span.start, best->span.end - best->span.start);
  if (const auto newline = code.find('\n');
      newline != std::string::npos || code.size() > 80) {
    size_t cut = std::min<size_t>(newline, 77);
    // Never inside a UTF-8 scalar (an identifier or message with multi-byte
    // characters).
    while (cut > 0 && cut < code.size() &&
           (static_cast<unsigned char>(code[cut]) & 0xc0) == 0x80) {
      --cut;
    }
    code = code.substr(0, cut) + "...";
  }
  std::string note;
  if (assertion) {
    note = "Static assertion: the condition holds for target '" +
           analysis.target + "' (checked at compile time, no code).";
  } else if (best->constant) {
    note = "`usize` constant **" +
           std::to_string(static_cast<uint64_t>(*best->constant)) +
           "** for target '" + analysis.target + "' (" +
           (word == "size_of"    ? "alloc size"
            : word == "align_of" ? "ABI alignment"
                                 : "byte offset of the field path") +
           ").";
  } else {
    note =
        "`usize`: answered per instance (the type is a generic parameter; each "
        "instance is laid out when lowered).";
  }
  return std::make_pair(best->span, "```agni\n" + code + "\n```\n\n" + note);
}

}  // namespace crux::lsp
