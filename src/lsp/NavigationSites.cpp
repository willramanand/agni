#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Server.hpp"
#include "lsp/Systems.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Literals.hpp"
#include "syntax/Token.hpp"

namespace Agni::lsp {
namespace {

// The checker folds a constant `$"..."` in place to one text literal (D607)
// keeping the literal's span; nullptr when it did not (runtime hole: E0901) or
// the literal sits inside an outer interpolation that folded first (its
// operands are gone). Iterative: bodies nest deeply.
const Expr* FoldedText(const Module& module, Span span) {
  std::vector<const Expr*> exprs;
  std::vector<const Stmt*> stmts;
  for (const auto& function : module.m_Functions) {
    if (function.m_Body) {
      stmts.push_back(function.m_Body.Get());
    }
  }
  for (const auto& constant : module.m_Constants) {
    if (constant.m_Expr) {
      exprs.push_back(constant.m_Expr.Get());
    }
  }
  for (const auto& global : module.m_Globals) {
    if (global.m_Initializer) {
      exprs.push_back(global.m_Initializer.Get());
    }
  }
  while (!exprs.empty() || !stmts.empty()) {
    if (!stmts.empty()) {
      const auto* stmt = stmts.back();
      stmts.pop_back();
      for (const auto* e : {&stmt->m_Expr, &stmt->m_Condition, &stmt->m_Place}) {
        if (*e) {
          exprs.push_back(e->Get());
        }
      }
      for (const auto& child : stmt->m_Statements) {
        if (child) {
          stmts.push_back(child.Get());
        }
      }
      for (const auto* s :
           {&stmt->m_Body, &stmt->m_Otherwise, &stmt->m_Init, &stmt->m_Increment}) {
        if (*s) {
          stmts.push_back(s->Get());
        }
      }
      continue;
    }
    const auto* e = exprs.back();
    exprs.pop_back();
    // The text segments and joins of one literal all carry its span: the
    // outermost node (seen first) decides; an unfolded join means a runtime
    // hole.
    if (e->m_Span.m_Start == span.m_Start && e->m_Span.m_End == span.m_End) {
      if (e->m_Kind == Expr::Kind::Integer && e->m_Literal == Expr::Literal::Text) {
        return e;
      }
      if (e->m_Kind == Expr::Kind::Binary && e->m_Interpolation) {
        return nullptr;
      }
    }
    for (const auto& arg : e->m_Args) {
      if (arg) {
        exprs.push_back(arg.Get());
      }
    }
    for (const auto& arm : e->m_Arms) {
      if (arm && arm->m_Guard) {
        exprs.push_back(arm->m_Guard.Get());
      }
      if (arm && arm->m_Expr) {
        exprs.push_back(arm->m_Expr.Get());
      }
      if (arm && arm->m_Body) {
        stmts.push_back(arm->m_Body.Get());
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
  for (const auto& function : module.m_Functions) {
    if (function.m_Body) {
      stmts.push_back(function.m_Body.Get());
    }
  }
  for (const auto& constant : module.m_Constants) {
    if (constant.m_Expr) {
      exprs.push_back(constant.m_Expr.Get());
    }
  }
  for (const auto& global : module.m_Globals) {
    if (global.m_Initializer) {
      exprs.push_back(global.m_Initializer.Get());
    }
  }
  for (const auto& assertion : module.m_StaticAsserts) {
    if (assertion.m_Expr) {
      exprs.push_back(assertion.m_Expr.Get());
    }
  }
  while (!exprs.empty() || !stmts.empty()) {
    if (!stmts.empty()) {
      const auto* stmt = stmts.back();
      stmts.pop_back();
      for (const auto* e : {&stmt->m_Expr, &stmt->m_Condition, &stmt->m_Place}) {
        if (*e) {
          exprs.push_back(e->Get());
        }
      }
      for (const auto& child : stmt->m_Statements) {
        if (child) {
          stmts.push_back(child.Get());
        }
      }
      for (const auto* s :
           {&stmt->m_Body, &stmt->m_Otherwise, &stmt->m_Init, &stmt->m_Increment}) {
        if (*s) {
          stmts.push_back(s->Get());
        }
      }
      continue;
    }
    const auto* e = exprs.back();
    exprs.pop_back();
    visit(*e);
    for (const auto& arg : e->m_Args) {
      if (arg) {
        exprs.push_back(arg.Get());
      }
    }
    for (const auto& arm : e->m_Arms) {
      if (arm && arm->m_Guard) {
        exprs.push_back(arm->m_Guard.Get());
      }
      if (arm && arm->m_Expr) {
        exprs.push_back(arm->m_Expr.Get());
      }
      if (arm && arm->m_Body) {
        stmts.push_back(arm->m_Body.Get());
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
  const auto& tokens = analysis.layout.m_Tokens;
  // The token holding the offset; a token ending exactly there (`take(` before
  // `new`) is only the neighbour, so it counts when no token starts at or after
  // the offset.
  auto at = std::partition_point(
      tokens.begin(), tokens.end(),
      [&](const Token& token) { return token.m_Span.m_End <= offset; });
  if ((at == tokens.end() || at->m_Span.m_Start > offset) && at != tokens.begin()) {
    --at;
  }
  if (at == tokens.end() || at->m_Kind != Token::Kind::Word || at->m_Text != "new" ||
      at->m_Span.m_Start > offset || at->m_Span.m_End < offset) {
    return std::nullopt;
  }
  const auto start = at->m_Span.m_Start, end = at->m_Span.m_End;
  // The checker records no link for the type of a `new`: resolve the spelled
  // path from the root.
  std::string name, spelled;  // spelled: as written (`mod::T`, c-debt-batch10)
  // Words joined by `::`: step over each `::` to the next word.
  for (++at; at != tokens.end() && at->m_Kind == Token::Kind::Word; at += 2) {
    name += at->m_Text;
    spelled += at->m_Text;
    if (at + 1 == tokens.end() || at[1].m_Text != "::") {
      break;
    }
    name += '.';
    spelled += "::";
  }
  if (name.empty() || !analysis.program || analysis.program->m_Units.empty()) {
    return std::nullopt;
  }
  const auto found = ResolveTypeReference(*analysis.program, 0, name);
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
  const auto& tokens = analysis.layout.m_Tokens;
  auto found = std::partition_point(
      tokens.begin(), tokens.end(),
      [&](const Token& token) { return token.m_Span.m_End <= offset; });
  if (found == tokens.end() || found->m_Span.m_Start > offset ||
      (found->m_Kind != Token::Kind::Char && found->m_Kind != Token::Kind::Text)) {
    return std::nullopt;
  }
  // Inside a `$"` hole (c-lsp-interp): the literal under the cursor in the hole
  // expression, nested `$"` read by span (its token keeps only the opener,
  // r2-7-end); hole code that is no literal and no symbol has no hover. The
  // braces belong to the outer literal.
  Token chosen = *found;
  if (chosen.m_Kind == Token::Kind::Text && chosen.m_Text.starts_with('$')) {
    Source scan;
    scan.m_Text = analysis.source->m_Text;
    for (;;) {
      std::vector<InterpolationHole> holes;
      if (!TryInterpolationHoles(scan, chosen.m_Span.m_Start, holes)) {
        return std::nullopt;
      }
      const auto hole = std::find_if(
          holes.begin(), holes.end(),
          [&](const auto& h) { return h.m_Open < offset && offset < h.m_Close; });
      if (hole == holes.end()) {
        break;
      }
      std::vector<Token> inner;
      if (!TryLexInterpolationHole(scan, hole->m_Open + 1, hole->m_Split, inner)) {
        return std::nullopt;
      }
      const auto part =
          std::find_if(inner.begin(), inner.end(), [&](const Token& t) {
            return t.m_Kind != Token::Kind::End && t.m_Span.m_Start <= offset &&
                   offset < t.m_Span.m_End;
          });
      if (part == inner.end() ||
          (part->m_Kind != Token::Kind::Text && part->m_Kind != Token::Kind::Char)) {
        return std::nullopt;
      }
      chosen = Token{scan.m_Text.substr(part->m_Span.m_Start,
                                      part->m_Span.m_End - part->m_Span.m_Start),
                     part->m_Span, part->m_Kind};
      if (!chosen.m_Text.starts_with('$')) {
        break;
      }
    }
  }
  const Token* at = &chosen;
  Source scratch;
  scratch.m_Text = at->m_Text;
  std::string code, note;
  if (at->m_Kind == Token::Kind::Char) {
    size_t cursor = 0;
    uint32_t scalar = 0;
    if (!TryScanCharLiteral(scratch, cursor, scalar)) {
      return std::nullopt;
    }
    char hex[16];
    if (at->m_Text.front() == 'b') {
      std::snprintf(hex, sizeof hex, "0x%02X", static_cast<unsigned>(scalar));
      code = at->m_Text + ": u8";
      note = "Byte value " + std::to_string(scalar) + " (" + hex + ").";
    } else {
      std::snprintf(hex, sizeof hex, "U+%04X", static_cast<unsigned>(scalar));
      code = at->m_Text + ": char";
      note = std::string("Unicode scalar ") + hex + " (" +
             std::to_string(scalar) + ").";
    }
  } else {
    // `$"` / `$"""` interpolated text: decode_text does not read holes, so no
    // byte count; constant holes fold to one static literal (D607), runtime
    // ones are E0901.
    const bool interpolated = at->m_Text.front() == '$';
    // R6a.9g: `b"..."` byte strings hover as `Slice<u8>` with their byte
    // count.
    const bool byte_string = at->m_Text.starts_with("b\"");
    const size_t prefix = interpolated || byte_string ? 1 : 0;
    const Token whole{at->m_Text, {0, at->m_Text.size()}, Token::Kind::Text};
    std::string bytes;
    if (!interpolated) {
      const bool decoded = byte_string
                               ? TryDecodeByteText(scratch, whole, bytes)
                               : TryDecodeText(scratch, whole, bytes);
      if (!decoded) {
        return std::nullopt;
      }
    }
    // Long literals are cut (on a UTF-8 boundary, never inside an escape such
    // as
    // `\u{1F600}`) so the hover stays one short line.
    // Raw `"""` text (D561) has no escapes: a `\` there is one plain byte
    // (c-debt-batch2).
    const bool raw = at->m_Text.compare(prefix, 3, "\"\"\"") == 0;
    size_t cut = at->m_Text.size();
    if (cut > 80) {
      cut = 77;
      while (cut > 0 &&
             (static_cast<unsigned char>(at->m_Text[cut]) & 0xc0) == 0x80) {
        --cut;
      }
      for (size_t i = 0; i < cut && !raw; ++i) {
        if (at->m_Text[i] != '\\') {
          continue;
        }
        size_t end = i + 2;  // `\n`, `\\`, `\"` ...
        if (i + 1 < at->m_Text.size() && at->m_Text[i + 1] == 'x') {
          end = i + 4;  // `\xNN`
        }
        if (i + 1 < at->m_Text.size() && at->m_Text[i + 1] == 'u') {
          const auto close = at->m_Text.find('}', i);
          end = close == std::string::npos ? at->m_Text.size() : close + 1;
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
          std::min(at->m_Text.find_first_not_of('"', prefix) - prefix,
                   (at->m_Text.size() - prefix) / 2);
      const auto newline = at->m_Text.find('\n');
      cut = std::min(
          {cut, newline == std::string::npos ? at->m_Text.size() : newline});
      while (cut > 0 &&
             (at->m_Text[cut - 1] == '\r' || at->m_Text[cut - 1] == ' ')) {
        --cut;
      }
      code = cut < at->m_Text.size()
                 ? at->m_Text.substr(0, cut) + "..." + std::string(run, '"')
                 : at->m_Text;
    } else {
      code = cut < at->m_Text.size() ? at->m_Text.substr(0, cut) + "...\""
                                   : at->m_Text;
    }
    code += byte_string ? ": Slice<u8>" : ": StringView";
    const Expr* folded =
        interpolated && analysis.program && !analysis.program->m_Units.empty()
            ? FoldedText(analysis.program->m_Units[0]->m_Module, at->m_Span)
            : nullptr;
    if (folded) {
      // In a code block: the value may hold backticks (a fence closes only at
      // a line start, and the quoted line starts with `"`).
      note = std::string("Interpolated text") + (raw ? " (raw)" : "") +
             ", folded: byte_len " + std::to_string(folded->m_Text.size()) +
             " (UTF-8, static).\n\n```agni\n" + QuotedValue(folded->m_Text) +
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
  return std::make_pair(at->m_Span, "```agni\n" + code + "\n```\n\n" + note);
}

// c-static-assert-ed3: `memory::size_of<T>()` / `align_of<T>()` /
// `offset_of<T>(.f)` hover the usize the checker folded for the current target
// (one layout walker, D666); `static_assert` hovers that its condition held (a
// failing one shows its E0835 diagnostic instead).
std::optional<std::pair<Span, std::string>> Server::LayoutSite(
    Analysis& analysis, size_t offset) {
  if (!analysis.program || analysis.program->m_Units.empty()) {
    return std::nullopt;
  }
  const auto& tokens = analysis.layout.m_Tokens;
  const auto at = std::partition_point(
      tokens.begin(), tokens.end(),
      [&](const Token& token) { return token.m_Span.m_End <= offset; });
  if (at == tokens.end() || at->m_Span.m_Start > offset ||
      at->m_Kind != Token::Kind::Word) {
    return std::nullopt;
  }
  const auto& word = at->m_Text;
  const bool assertion = word == "static_assert";
  if (!assertion && word != "size_of" && word != "align_of" &&
      word != "offset_of") {
    return std::nullopt;
  }
  const Expr* best = nullptr;
  EachExpr(analysis.program->m_Units[0]->m_Module, [&](const Expr& e) {
    if (e.m_Span.m_Start > at->m_Span.m_Start || e.m_Span.m_End < at->m_Span.m_End ||
        (best &&
         best->m_Span.m_End - best->m_Span.m_Start <= e.m_Span.m_End - e.m_Span.m_Start)) {
      return;
    }
    // The checker tags each folded query (layout_query): offset_of becomes an
    // Integer (args gone); size_of / align_of stay a PointerMethod (a generic
    // `T` is answered per instance, no constant); a held assertion = `true`.
    const bool match =
        assertion ? e.m_Kind == Expr::Kind::Boolean && e.m_Span.m_Start == at->m_Span.m_Start
        : word == "offset_of"
            ? e.m_LayoutQuery && e.m_Kind == Expr::Kind::Integer
            : e.m_LayoutQuery && e.m_Kind == Expr::Kind::PointerMethod && e.m_Text == word;
    if (match) {
      best = &e;
    }
  });
  if (!best) {
    return std::nullopt;
  }
  const auto& text = analysis.source->m_Text;
  auto code = text.substr(best->m_Span.m_Start, best->m_Span.m_End - best->m_Span.m_Start);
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
  } else if (best->m_Constant) {
    note = "`usize` constant **" +
           std::to_string(static_cast<uint64_t>(*best->m_Constant)) +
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
  return std::make_pair(best->m_Span, "```agni\n" + code + "\n```\n\n" + note);
}

}  // namespace Agni::lsp
