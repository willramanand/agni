// textDocument/hover and textDocument/definition.
#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "analysis/resolution.h"
#include "analysis/resolution_index.h"
#include "doc/model.h"
#include "ffi/bind_c/bind_c.h"
#include "language/capabilities.h"
#include "lsp/NavigationConformance.hpp"
#include "lsp/NavigationGenerics.hpp"
#include "lsp/NavigationOwnership.hpp"
#include "lsp/bounds.h"
#include "lsp/docs.h"
#include "lsp/documents.h"
#include "lsp/interval_index.h"
#include "lsp/positions.h"
#include "lsp/project_navigation.h"
#include "lsp/server.h"
#include "lsp/systems.h"
#include "model/annotation.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/generic_param.h"
#include "model/type.h"
#include "protocol/json.h"
#include "sema/name_lookup.h"
#include "sema/receiver_view.h"
#include "source/package_spelling.h"
#include "source/span.h"
#include "support/tool_name.h"
#include "syntax/lexer.h"
#include "syntax/literals.h"
#include "syntax/path_spans.h"
#include "syntax/token.h"

namespace crux::lsp {
// Interval indexes over this document's references and type paths, built once
// per analysis.
void Server::IndexPositions(Analysis& analysis) {
  if (analysis.reference_spans) {
    return;
  }
  std::vector<IntervalIndex::Entry> references;
  for (size_t i = 0; i < analysis.index.references.size(); ++i) {
    const auto& reference = analysis.index.references[i];
    if (reference.file == analysis.source->path) {
      references.push_back({reference.span.start, reference.span.end, i});
    }
  }
  std::vector<IntervalIndex::Entry> type_paths;
  type_paths.reserve(analysis.layout.type_paths.size());
  for (size_t i = 0; i < analysis.layout.type_paths.size(); ++i) {
    type_paths.push_back({analysis.layout.type_paths[i].start,
                          analysis.layout.type_paths[i].end, i});
  }
  analysis.reference_spans.emplace(std::move(references));
  analysis.type_path_spans.emplace(std::move(type_paths));
  ++stats_.position_indexes;
}
namespace {
// c-raw-mem-ed4: a `Self` / `drop fn` target word and the struct / enum it
// names.
struct OwnerWord {
  Span span;
  std::string owner;
  bool self = false;
};
std::optional<OwnerWord> FindOwnerWord(const Analysis& analysis, size_t offset);
std::string OwnerWordNote(const OwnerWord& word, const std::string& params);
std::optional<std::pair<Span, std::string>> UserAnnotationSite(
    const Analysis& analysis, size_t offset, bool full_span) {
  if (!analysis.program || analysis.program->units.empty()) {
    return std::nullopt;
  }
  const auto scan = [&](const std::vector<UserAnnotation>& list)
      -> std::optional<std::pair<Span, std::string>> {
    for (const auto& ua : list) {
      const Span span = full_span ? ua.span : ua.path_span;
      if (!ua.display_value.empty() && span.start <= offset &&
          offset < span.end) {
        return std::pair{span, ua.display_value};
      }
    }
    return std::nullopt;
  };
  const auto& mod = analysis.program->units[0]->module;
  for (const auto& s : mod.structures) {
    if (auto v = scan(s.user_annotations)) {
      return v;
    }
    for (const auto& f : s.fields) {
      if (auto v = scan(f.user_annotations)) {
        return v;
      }
    }
  }
  for (const auto& e : mod.enumerations) {
    if (auto v = scan(e.user_annotations)) {
      return v;
    }
    for (const auto& var : e.variants) {
      if (auto v = scan(var.user_annotations)) {
        return v;
      }
      for (const auto& f : var.fields) {
        if (auto v = scan(f.user_annotations)) {
          return v;
        }
      }
    }
  }
  for (const auto& fn : mod.functions) {
    if (auto v = scan(fn.user_annotations)) {
      return v;
    }
  }
  return std::nullopt;
}
std::optional<std::string> UserAnnotationValue(const Analysis& analysis,
                                               size_t offset) {
  if (auto hit = UserAnnotationSite(analysis, offset, false)) {
    return std::move(hit->second);
  }
  return std::nullopt;
}
}  // namespace
// The checker-recorded link under `offset` (the innermost; ties -> the first
// recorded), else a type path resolved by the checker.
std::optional<SymbolReference> Server::ResolveAt(Analysis& analysis,
                                                 size_t offset) {
  IndexPositions(analysis);
  const SymbolReference* best = nullptr;
  for (const auto i : analysis.reference_spans->Containing(offset)) {
    const auto& reference = analysis.index.references[i];
    if (!best || reference.span.end - reference.span.start <
                     best->span.end - best->span.start) {
      best = &reference;
    }
  }
  if (best) {
    return *best;
  }
  if (!analysis.program || analysis.program->units.empty()) {
    return {};
  }
  const auto& text = analysis.source->text;
  for (const auto path : analysis.type_path_spans->Containing(offset)) {
    const auto& type_path = analysis.layout.type_paths[path];
    const auto segments = PathSpans(text, type_path.start, type_path.end);
    std::string name;
    for (size_t i = 0; i < segments.size(); ++i) {
      name += (i ? "." : "") + text.substr(segments[i].start,
                                           segments[i].end - segments[i].start);
      if (offset < segments[i].start || offset > segments[i].end) {
        continue;
      }
      std::optional<SymbolReference> found;
      const auto& unit = *analysis.program->units[0];
      if (i + 1 == segments.size()) {
        found = resolve_type_reference(*analysis.program, 0, name);
      } else if (auto module = unit.imports.find(name);
                 module != unit.imports.end()) {
        found = describe_module(*analysis.program->units.at(module->second));
      }
      if (found) {
        found->file = analysis.source->path;
        found->span = segments[i];
      } else if (name == "Self") {
        break;  // the method's owner, below
      }
      return found;
    }
  }
  const auto word = FindOwnerWord(analysis, offset);
  if (!word) {
    return {};
  }
  auto found = resolve_type_reference(*analysis.program, 0, word->owner);
  if (found) {
    found->file = analysis.source->path;
    found->span = word->span;
  }
  return found;
}
namespace {
// c-raw-mem-ed4: `Self` inside a method (D482) and the target of `drop fn
// Holder(..)` (D480) name the owning struct / enum; the checker records no link
// for either spelling.
std::optional<OwnerWord> FindOwnerWord(const Analysis& analysis,
                                       size_t offset) {
  if (!analysis.program || analysis.program->units.empty()) {
    return std::nullopt;
  }
  const auto& tokens = analysis.layout.tokens;
  const auto at = std::partition_point(
      tokens.begin(), tokens.end(),
      [&](const Token& token) { return token.span.end < offset; });
  if (at == tokens.end() || at->span.start > offset ||
      at->kind != Token::kWord) {
    return std::nullopt;
  }
  OwnerWord word{at->span, "", at->text == "Self"};
  if (word.self) {
    for (const auto& function : analysis.program->units[0]->module.functions) {
      if (function.span.start <= offset && offset < function.span.end) {
        const auto dot = function.name.find('.');
        word.owner = !function.destructor_target.empty()
                         ? function.destructor_target
                     : dot != std::string::npos ? function.name.substr(0, dot)
                                                : std::string();
        break;
      }
    }
  } else if (at - tokens.begin() >= 2 && at[-1].text == "fn" &&
             at[-2].text == "drop") {
    word.owner = at->text;
  }
  if (word.owner.empty()) {
    return std::nullopt;
  }
  return word;
}
// The note for an OwnerWord hover: what `Self` stands for / that the destructor
// runs per instance of a generic struct. `params` = the owner's written `<A,
// B>` (empty: not generic).
std::string OwnerWordNote(const OwnerWord& word, const std::string& params) {
  const auto shown = "`" + word.owner + params + "`";
  if (word.self) {
    return "`Self` here is " + shown +
           (params.empty() ? "."
                           : " (the parametric instance of this method).");
  }
  return params.empty() ? "Destructor of " + shown + "."
                        : "Destructor of generic " + shown +
                              ": runs per instance (each concrete `" +
                              word.owner + "<..>` drops through its own copy).";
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
    } catch (...) {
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
  } catch (...) {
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
Json Server::Hover(Document& document, const Json& params) {
  if (auto ui = ProjectRequest(document, params, NavigationKind::kHover)) {
    return std::move(*ui);
  }
  auto* analysis = Current(document);
  if (!analysis) {
    return {};
  }
  const LineIndex lines(analysis->source->text);
  const auto offset = lines.Offset(params.Get("position"), utf8_);
  if (!offset) {
    return {};
  }
  auto found = ResolveAt(*analysis, *offset);
  const auto explained = DiagnosticHover(*analysis, *offset);  // D264
  if (!found) {
    // No symbol here: a diagnostic's explain text (D264), else the systems
    // notes (D262): the heap size a `new` allocates, or an item compiled out
    // for the target.
    Span at;
    std::string note;
    if (const auto conformed = FindConformanceSite(*analysis, *offset);
        conformed) {
      // IS1 C3: list item / statement interface, `type T.Name`, requirement
      // name.
      at = conformed->at;
      note = conformed->note +
             (explained ? "\n\n---\n\n" + explained->second : "");
    } else if (const auto generic = GenericSite(*analysis, *offset); generic) {
      // The parameter first; the E0901 explain text (first parameter) after it.
      at = generic->first;
      note = generic->second +
             (explained ? "\n\n---\n\n" + explained->second : "");
    } else if (const auto flagged =
                   explained ? BuiltinSite(*analysis, *offset) : std::nullopt;
               flagged) {
      // A builtin under a diagnostic (e.g. `i32` in a runtime `$"` hole,
      // E0901): its doc first, the explain text after it (like a generic
      // parameter).
      at = flagged->first;
      note = flagged->second + "\n\n---\n\n" + explained->second;
    } else if (explained) {
      at = explained->first;
      note = explained->second;
    } else if (const auto layout = LayoutSite(*analysis, *offset); layout) {
      at = layout->first;
      note = layout->second;
    } else if (const auto site = NewSite(*analysis, *offset); site) {
      at = site->first;
      note = site->second;
    } else if (const auto builtin = BuiltinSite(*analysis, *offset); builtin) {
      at = builtin->first;
      note = builtin->second;
    } else if (const auto literal = LiteralSite(*analysis, *offset); literal) {
      at = literal->first;
      note = literal->second;
    } else if (const auto ua = UserAnnotationSite(*analysis, *offset, true);
               ua) {
      at = ua->first;
      note = "Evaluated annotation: `" + ua->second + "`" +
             (explained ? "\n\n---\n\n" + explained->second : "");
    } else {
      for (const auto& span : analysis->inactive) {
        if (span.start <= *offset && *offset < span.end) {
          at = span;
          note =
              "Inactive: compiled out for target '" + analysis->target + "'.";
          break;
        }
      }
    }
    if (note.empty()) {
      return {};
    }
    return Json::Object()
        .Set("contents", Json::Object()
                             .Set("kind", Json::String("markdown"))
                             .Set("value", Json::String(note)))
        .Set("range", lines.Range(at, utf8_));
  }
  // A method of a generic struct at a call site: the instance's signature
  // (c-generic-methods).
  const auto instance_call = MethodInstanceNote(
      *analysis, *found, [&](size_t at) { return ResolveAt(*analysis, at); });
  auto detail = std::move(found->detail);
  // `///` lines above the declaration (D234), after the code block; not for a
  // local.
  std::string documentation;
  if (found->kind != SymbolReference::Local &&
      found->declaration.end > found->declaration.start) {
    if (const auto* owner = UnitText(*analysis, found->target)) {
      Docs docs;
      documentation = docs(*owner, found->declaration);
    }
  }
  // D7.4 (L7.6): ownership metadata (receiver view, borrow origin, Caps +
  // failing path, closure captures, live-across-await, allocation marker) sits
  // after systems layout/value and before doc comments.
  const auto systems = SystemsBlock(*analysis, *found);
  if (auto ownership = OwnershipHoverNotes(*analysis, *found, systems);
      !ownership.empty()) {
    documentation =
        ownership + (documentation.empty() ? "" : "\n\n" + documentation);
  }
  // Systems block (D262): layout / constant value / `@target` state, between
  // code and docs.
  if (!systems.empty()) {
    documentation =
        systems + (documentation.empty() ? "" : "\n\n" + documentation);
  }
  if (const auto evaluated = UserAnnotationValue(*analysis, *offset)) {
    const std::string line = "Evaluated annotation: `" + *evaluated + "`";
    documentation =
        line + (documentation.empty() ? "" : "\n\n" + documentation);
  }
  // `Pair<u8, u64>` (c5): the instance's text in the code block, its layout
  // first.
  if (const auto instance = DescribeInstance(*analysis, *offset, *found)) {
    const auto name = instance->text.substr(0, instance->text.find('<'));
    if (detail.ends_with(name)) {
      detail += instance->text.substr(name.size());
    }
    if (!instance->facts.empty()) {
      documentation = instance->facts +
                      (documentation.empty() ? "" : "\n\n" + documentation);
    }
  }
  // c-raw-mem-ed4: `Self` (D482) / `drop fn Holder` (D480): what the owner word
  // stands for.
  if (const auto word = FindOwnerWord(*analysis, *offset);
      word && found->span.start == word->span.start &&
      (found->kind == SymbolReference::Structure ||
       found->kind == SymbolReference::Enumeration)) {
    std::string owner_params;
    const auto& text = analysis->source->text;
    if (found->target == analysis->source->path &&
        found->declaration.end < text.size() &&
        text[found->declaration.end] == '<') {
      // The `>` matching the list's `<`: a nested bound (`<T: Show<u8>>`) keeps
      // its own `>` (c-debt-batch2). Parser tokens (c-debt-batch3): comments
      // are no tokens; a declaration list keeps a nested `>>` joined, so each
      // leading `>` closes one level.
      auto close = std::string::npos;
      const auto limit = std::min(text.size(), found->declaration.end + 201);
      const auto& lexed = analysis->layout.tokens;
      size_t depth = 0;
      for (auto t = std::partition_point(lexed.begin(), lexed.end(),
                                         [&](const crux::Token& token) {
                                           return token.span.start <
                                                  found->declaration.end;
                                         });
           t != lexed.end() && t->span.start < limit &&
           close == std::string::npos;
           ++t) {
        if (t->kind != crux::Token::kSymbol) {
          continue;
        }
        if (t->text == "<") {
          ++depth;
        }
        // `>=` / `>>=` in a default (`<N: usize = A >= B>`) compare, never
        // close.
        if (t->text.find_first_not_of('>') != std::string::npos) {
          continue;
        }
        for (size_t i = 0; i < t->text.size() && t->text[i] == '>' && depth > 0;
             ++i) {
          if (--depth == 0) {
            close = t->span.start + i;
            break;
          }
        }
      }
      if (close != std::string::npos) {
        owner_params = text.substr(found->declaration.end,
                                   close + 1 - found->declaration.end);
      }
    }
    const auto note = OwnerWordNote(*word, owner_params);
    documentation =
        note + (documentation.empty() ? "" : "\n\n" + documentation);
  }
  // IS1 C3: `fn T.m` meeting a requirement says which (`satisfies
  // Drawable.draw`). L5.4: derived contract card (`alloc`, `panics`, `blocks`,
  // `thread`) for hovered functions.
  if (analysis->program && (found->kind == SymbolReference::Method ||
                            found->kind == SymbolReference::Function)) {
    std::string met;
    std::optional<doc::ContractCard> hovered_contract;
    for (const auto& unit : analysis->program->units) {
      if (unit->source->path != found->target) {
        continue;
      }
      for (const auto& function : unit->module.functions) {
        const auto at = describe(*unit, function).declaration;
        if (at.start != found->declaration.start ||
            at.end != found->declaration.end) {
          continue;
        }
        if (!hovered_contract && function.public_symbol) {
          hovered_contract =
              doc::DeriveContract(*analysis->program, *unit, function);
        }
        for (const auto& text :
             SatisfiedRequirements(*analysis->program, *unit, function)) {
          met += (met.empty() ? "" : ", ") + ("`" + text + "`");
        }
      }
      if (!hovered_contract) {
        for (const auto& iface : unit->module.interfaces) {
          if (!iface.public_symbol) {
            continue;
          }
          for (const auto& req : iface.requirements) {
            const auto at = describe(*unit, req).declaration;
            if (at.start == found->declaration.start &&
                at.end == found->declaration.end) {
              auto card = doc::DeriveSignatureContract(*analysis->program, req);
              if (iface.name == "Allocator") {
                card.alloc = doc::ContractLevel::kMay;
              } else if (iface.name == "Read" || iface.name == "Write" ||
                         iface.name == "Flush" || iface.name == "Seek") {
                card.blocks = doc::ContractLevel::kMay;
                card.panics = doc::ContractLevel::kMay;
              } else if (iface.name != "Eq" && iface.name != "Order" &&
                         iface.name != "Hash" && iface.name != "Describe" &&
                         iface.name != "Copy" && iface.name != "Operation") {
                card.panics = doc::ContractLevel::kMay;
              }
              hovered_contract = card;
              break;
            }
          }
          if (hovered_contract) {
            break;
          }
        }
      }
    }
    if (hovered_contract) {
      const std::string line =
          "Contract: " + doc::ContractSummaryText(*hovered_contract);
      documentation =
          line + (documentation.empty() ? "" : "\n\n" + documentation);
    }
    if (!met.empty()) {
      documentation = "Satisfies " + met + "." +
                      (documentation.empty() ? "" : "\n\n" + documentation);
    }
  }
  // R6a.9e slice 2 (D790): an item of a `[c-import.*]` synthetic package (id
  // `c_import_<root>`) says it is a C binding and from which header (bind-c's
  // banner line names it).
  if (analysis->program) {
    for (const auto& unit : analysis->program->units) {
      if (unit->source->path != found->target ||
          !unit->package_id.starts_with("c_import_")) {
        continue;
      }
      const auto& text = unit->source->text;
      const auto cli = tool_name;
      std::string marker = "C import (" + std::string(cli) + " bind-c).";
      constexpr auto kPrefix = bind_c::kBannerAgni;
      const auto start = kPrefix.size() + bind_c::kBannerFrom.size();
      if (text.starts_with(kPrefix) &&
          text.compare(kPrefix.size(), bind_c::kBannerFrom.size(),
                       bind_c::kBannerFrom) == 0) {
        const auto end = text.find(bind_c::kBannerEnd, start);
        if (end != std::string::npos && end - start <= 256) {
          marker = "C import from `" + text.substr(start, end - start) + "` (" +
                   std::string(cli) + " bind-c).";
        }
      }
      if (!documentation.empty()) {
        marker += "\n\n";
        marker += documentation;
      }
      documentation = std::move(marker);
      break;
    }
  }
  if (instance_call) {
    documentation =
        *instance_call + (documentation.empty() ? "" : "\n\n" + documentation);
  }
  if (!found->deref_note.empty()) {
    documentation = found->deref_note +
                    (documentation.empty() ? "" : "\n\n" + documentation);
  }
  // The 64 KiB response cap covers the documentation too, so the code block
  // gives way.
  if (explained) {  // the error under the name: explain text after the symbol's
                    // own docs
    documentation += (documentation.empty() ? "" : "\n\n") +
                     std::string("---\n\n") + explained->second;
  }
  const auto budget =
      kMaxHoverBytes - std::min(documentation.size(), kMaxHoverBytes);
  if (detail.size() > budget) {
    // Response cap: cut on a UTF-8 boundary and say so inside the block.
    size_t cut = budget;
    while (cut > 0 &&
           (static_cast<unsigned char>(detail[cut]) & 0xc0) == 0x80) {
      --cut;
    }
    detail.resize(cut);
    detail += "\n// ... hover truncated at " + std::to_string(kMaxHoverBytes) +
              " bytes";
  }
  return Json::Object()
      .Set("contents",
           Json::Object()
               .Set("kind", Json::String("markdown"))
               .Set("value",
                    Json::String(
                        "```agni\n" + detail + "\n```" +
                        (documentation.empty() ? "" : "\n\n" + documentation))))
      .Set("range", lines.Range(found->span, utf8_));
}
Json Server::Definition(Document& document, const Json& params) {
  if (auto ui = ProjectRequest(document, params, NavigationKind::kDefinition)) {
    return std::move(*ui);
  }
  auto* analysis = Current(document);
  if (!analysis) {
    return {};
  }
  const LineIndex lines(analysis->source->text);
  const auto offset = lines.Offset(params.Get("position"), utf8_);
  if (!offset) {
    return {};
  }
  auto found = ResolveAt(*analysis, *offset);
  if (!found) {
    // IS1 C3: a list item / statement interface -> the interface; `type T.Name`
    // -> the interface's `type Name;`; a requirement name -> itself + every
    // method meeting it.
    if (const auto conformed = FindConformanceSite(*analysis, *offset)) {
      if (conformed->targets.empty()) {
        return {};
      }
      if (conformed->targets.size() == 1) {
        return LocationJson(*analysis, conformed->targets.front());
      }
      auto all = Json::Array();
      for (const auto& where : conformed->targets) {
        all.Push(LocationJson(*analysis, where));
      }
      return all;
    }
    // A generic parameter use (fn / struct / enum / alias; `T` of `T.Name` too)
    // -> its declaration in this file (c-fmt-generics2); `Name` of `T.Name` ->
    // the bound interface's `type Name;` (c-generic-methods).
    if (const auto hit = GenericAt(*analysis, *offset)) {
      Location where;
      where.file = analysis->source->path;
      where.bytes = hit->site.param->span;
      if (hit->projection) {
        const auto& text = analysis->source->text;
        const auto name = std::string_view(text).substr(
            hit->projection->start,
            hit->projection->end - hit->projection->start);
        const auto bound = BoundDeclaring(*analysis->program, *hit->unit,
                                          *hit->site.param, name);
        if (!bound.type) {
          return {};
        }
        where.file = bound.file;
        where.bytes = bound.type->span;
      }
      return LocationJson(*analysis, where);
    }
    return {};
  }
  if (found->target.empty()) {
    return {};
  }
  Location where;
  where.file = found->target;
  where.bytes = found->declaration;
  // A bound call (`x.m()` on `T: I`) links to I's requirement `fn m`; every
  // conformance method `X.m` follows it, so the editor offers those methods too
  // (D-C98).
  const auto impls = InterfaceImplMethods(analysis->program, *found);
  if (impls.empty()) {
    return LocationJson(*analysis, where);
  }
  auto all = Json::Array().Push(LocationJson(*analysis, where));
  for (const auto& impl : impls) {
    all.Push(LocationJson(*analysis, impl));
  }
  return all;
}
namespace {
bool TypeWordChar(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == ':';
}
// The spelled type of a hover detail: `let x: T`, `Struct.field: T`, `const N:
// T`, or the result of `fn f(...): T`; empty when there is none (a void
// function, a name that is no value).
std::string DetailType(const SymbolReference& found) {
  auto line = found.detail.substr(found.detail.rfind('\n') + 1);
  switch (found.kind) {
    case SymbolReference::Local:
    case SymbolReference::Field:
    case SymbolReference::Constant: {
      const auto colon = line.find(": ");
      return colon == std::string::npos ? std::string()
                                        : line.substr(colon + 2);
    }
    case SymbolReference::Function:
    case SymbolReference::Method: {
      const auto open = line.find('(');
      if (open == std::string::npos) {
        return {};
      }
      size_t depth = 0, at = open;
      for (; at < line.size(); ++at) {
        depth += line[at] == '(';
        depth -= line[at] == ')';
        if (depth == 0) {
          break;
        }
      }
      const auto rest = line.substr(std::min(at + 1, line.size()));
      return rest.starts_with(": ") ? rest.substr(2) : std::string();
    }
    default:
      return {};
  }
}
}  // namespace
// D278: the declaration of the structure / enumeration a value's type names
// (the first one inside a reference, owner, optional or `Result`); a type name
// itself goes to its own declaration.
Json Server::TypeDefinition(Document& document, const Json& params) {
  auto* analysis = Current(document);
  if (!analysis || !analysis->program) {
    return {};
  }
  const LineIndex lines(analysis->source->text);
  const auto offset = lines.Offset(params.Get("position"), utf8_);
  if (!offset) {
    return {};
  }
  auto found = ResolveAt(*analysis, *offset);
  if (!found) {
    return {};
  }
  Location where;
  if (found->kind == SymbolReference::Structure ||
      found->kind == SymbolReference::Enumeration ||
      found->kind == SymbolReference::Alias) {
    where.file = found->target;
    where.bytes = found->declaration;
    return found->target.empty() ? Json() : LocationJson(*analysis, where);
  }
  const auto type = DetailType(*found);
  auto& program = *analysis->program;
  if (type.empty() || !program.structures || !program.enumerations) {
    return {};
  }
  for (size_t at = 0; at < type.size();) {
    if (!TypeWordChar(type[at])) {
      ++at;
      continue;
    }
    auto end = at;
    while (end < type.size() && TypeWordChar(type[end])) {
      ++end;
    }
    const auto word = type.substr(at, end - at);
    at = end;
    std::string module, name;
    for (const auto& [key, structure] : *program.structures) {
      if (structure->tuple) {
        continue;
      }
      if (display_name(key) == word) {
        module = structure->module_name;
        name = key.substr(module.size() + 1);
      }
    }
    for (const auto& [key, enumeration] : *program.enumerations) {
      if (module.empty() && display_name(key) == word) {
        module = enumeration->module_name;
        name = key.substr(module.size() + 1);
      }
    }
    if (module.empty()) {
      continue;
    }
    for (size_t unit = 0; unit < program.units.size(); ++unit) {
      if (program.units[unit]->module.name != module) {
        continue;
      }
      if (const auto type_reference =
              resolve_type_reference(program, unit, name);
          type_reference && !type_reference->target.empty()) {
        where.file = type_reference->target;
        where.bytes = type_reference->declaration;
        return LocationJson(*analysis, where);
      }
    }
  }
  return {};
}
}  // namespace crux::lsp
