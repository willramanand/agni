// textDocument/semanticTokens/{full,full/delta,range}
// (history.md#editor-tooling-r3 R3c.5, D220, D251): resolved identifiers only,
// from the checker's references of this document plus the type paths it
// resolved. Keywords, literals and comments stay with tree-sitter / TextMate.
#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "lsp/documents.h"
#include "lsp/positions.h"
#include "lsp/protocol.h"
#include "lsp/server.h"
#include "protocol/Json.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/PathSpans.hpp"
#include "syntax/Token.hpp"

namespace Agni::lsp {
using Agni::Protocol::Json;
namespace {
// Legend order is the wire encoding: the index into these arrays.
enum TokenType : uint32_t {
  kNamespace,
  kTypeName,
  kStruct,
  kEnum,
  kEnumMember,
  kFunctionName,
  kMethodName,
  kProperty,
  kVariable,
  kTypeParameter,  // R4c c1 generic parameter names (D559), declarations only
  kString,         // raw `"""` text (D561), one token per line
};
constexpr std::array<std::string_view, 11> kTokenTypes = {
    "namespace",  "type",          "struct", "enum",
    "enumMember", "function",      "method", "property",
    "variable",   "typeParameter", "string"};
enum TokenModifier : uint32_t {
  kDeclaration = 1u << 0,
  kReadonly = 1u << 1,
  kDefaultLibrary = 1u
      << 2,  // builtin types (D369); std declarations once std ships
  kMutable = 1u << 3,
  kPublic = 1u << 4,
};
constexpr std::array<std::string_view, 5> kTokenModifiers = {
    "declaration", "readonly", "defaultLibrary", "mutable", "public"};
uint32_t TypeOf(SymbolReference::Kind kind) {
  switch (kind) {
    case SymbolReference::Local:
      return kVariable;
    case SymbolReference::Function:
      return kFunctionName;
    case SymbolReference::Method:
      return kMethodName;
    case SymbolReference::Structure:
      return kStruct;
    case SymbolReference::Field:
      return kProperty;
    case SymbolReference::Enumeration:
      return kEnum;
    case SymbolReference::Variant:
      return kEnumMember;
    case SymbolReference::Constant:
      return kVariable;
    case SymbolReference::Module:
      return kNamespace;
    case SymbolReference::Alias:
      return kTypeName;
  }
  return kVariable;
}
uint32_t ModifiersOf(const SymbolReference& reference) {
  uint32_t bits = 0;
  if (reference.file == reference.target &&
      reference.span.m_Start == reference.declaration.m_Start &&
      reference.span.m_End == reference.declaration.m_End) {
    bits |= kDeclaration;
  }
  if (reference.kind == SymbolReference::Constant) {
    bits |= kReadonly;
  }
  if (reference.kind == SymbolReference::Local &&
      reference.detail.rfind("var ", 0) == 0) {
    bits |= kMutable;
  }
  if (reference.kind != SymbolReference::Local && reference.public_symbol) {
    bits |= kPublic;
  }
  return bits;
}
struct Token {
  size_t start = 0, end = 0;
  uint32_t type = 0, modifiers = 0;
};
}  // namespace

Json Server::SemanticTokensLegend() {
  auto types = Json::Array();
  for (const auto name : kTokenTypes) {
    types.Push(Json::String(std::string(name)));
  }
  auto modifiers = Json::Array();
  for (const auto name : kTokenModifiers) {
    modifiers.Push(Json::String(std::string(name)));
  }
  return Json::Object()
      .Set("tokenTypes", std::move(types))
      .Set("tokenModifiers", std::move(modifiers));
}
// The encoded token stream of the document's analysis over [from, to) bytes, at
// most semantic_token_cap tokens (max_semantic_tokens; more -> cut, counted,
// announced).
std::optional<std::vector<uint32_t>> Server::SemanticData(Document& document,
                                                          size_t from,
                                                          size_t to) {
  auto* analysis = Current(document);
  if (!analysis) {
    return {};
  }
  const auto& text = analysis->source->m_Text;
  std::vector<Token> tokens;
  for (const auto& reference : analysis->index.references) {
    if (reference.file != analysis->source->m_Path ||
        reference.span.m_End <= reference.span.m_Start ||
        reference.span.m_End > text.size()) {
      continue;
    }
    tokens.push_back({reference.span.m_Start, reference.span.m_End,
                      TypeOf(reference.kind), ModifiersOf(reference)});
    // D369: the receiver type of a method declaration (`fn Point.sum`) before
    // the name.
    const bool declaration = (ModifiersOf(reference) & kDeclaration) != 0;
    if (reference.kind == SymbolReference::Method && declaration &&
        analysis->program && reference.span.m_Start > 1 &&
        text[reference.span.m_Start - 1] == '.') {
      auto start = reference.span.m_Start - 1;
      while (start > 0 &&
             (std::isalnum(static_cast<unsigned char>(text[start - 1])) ||
              text[start - 1] == '_')) {
        --start;
      }
      const auto type = text.substr(start, reference.span.m_Start - 1 - start);
      if (const auto found = type.empty() ? std::nullopt
                                          : resolve_type_reference(
                                                *analysis->program, 0, type)) {
        tokens.push_back({start, reference.span.m_Start - 1, TypeOf(found->kind),
                          ModifiersOf(*found) & ~uint32_t{kDeclaration}});
      }
    }
  }
  // D369: an import's module prefixes (`shapes::` in `import shapes::geometry
  // as geo;`); the last segment and the alias come from the references above.
  for (const auto& [module, span] : analysis->imports) {
    (void)module;
    if (span.m_End > text.size() || span.m_End <= span.m_Start) {
      continue;
    }
    // The span starts at the first `@target(...)` annotation when there is one.
    // Parser tokens, not a text scan (c-debt-batch2): comments are no tokens,
    // so a comment holding `import` (or sitting between path segments) misleads
    // nothing. The keyword is the first word `import` in the span; each word
    // followed by `::` is a module prefix.
    const auto& lexed = analysis->layout.tokens;
    auto at = std::partition_point(
        lexed.begin(), lexed.end(),
        [&](const Agni::Token& t) { return t.span.m_Start < span.m_Start; });
    while (at != lexed.end() && at->span.m_Start < span.m_End &&
           !(at->kind == Agni::Token::kWord && at->text == "import")) {
      ++at;
    }
    if (at == lexed.end() || at->span.m_Start >= span.m_End) {
      continue;
    }
    for (++at; at != lexed.end() && at + 1 != lexed.end() &&
               at->span.m_End <= span.m_End && at->kind == Agni::Token::kWord &&
               (at + 1)->text == "::";
         at += 2) {
      tokens.push_back({at->span.m_Start, at->span.m_End, kNamespace, 0});
    }
  }
  // Type paths the checker resolved (signatures, annotations): module segments
  // + the type.
  if (analysis->program && !analysis->program->units.empty()) {
    const auto& unit = *analysis->program->units[0];
    for (const auto& type_path : analysis->layout.type_paths) {
      const auto segments = PathSpans(text, type_path.m_Start, type_path.m_End);
      std::string name;
      for (size_t i = 0; i < segments.size(); ++i) {
        name +=
            (i ? "." : "") +
            text.substr(segments[i].m_Start, segments[i].m_End - segments[i].m_Start);
        std::optional<SymbolReference> found;
        if (segments.size() == 1 && IsBuiltinTypeName(name)) {
          // D369: a builtin type (i32, bool, ...) is the default library's
          // type.
          tokens.push_back(
              {segments[i].m_Start, segments[i].m_End, kTypeName, kDefaultLibrary});
          continue;
        }
        if (i + 1 == segments.size()) {
          found = resolve_type_reference(*analysis->program, 0, name);
        } else if (unit.imports.contains(name)) {
          found.emplace();
          found->kind = SymbolReference::Module;
        }
        if (found) {
          tokens.push_back(
              {segments[i].m_Start, segments[i].m_End, TypeOf(found->kind),
               found->kind == SymbolReference::Module
                   ? 0
                   : ModifiersOf(*found) & ~uint32_t{kDeclaration}});
        }
      }
    }
  }
  // Generic parameter names (D559): parsed only, so no checker references;
  // `const N` reads as a readonly type parameter.
  if (analysis->program && !analysis->program->units.empty()) {
    for (const auto& site : GenericSites(analysis->program->units[0]->module,
                                         analysis->layout.tokens)) {
      const auto& span = site.param->span;
      if (span.m_End <= span.m_Start || span.m_End > text.size()) {
        continue;
      }
      tokens.push_back(
          {span.m_Start, span.m_End, kTypeParameter,
           kDeclaration | (site.param->const_type ? kReadonly : 0u)});
      for (const auto& use : GenericUses(analysis->layout.tokens, site)) {
        if (use.m_End <= text.size()) {
          tokens.push_back({use.m_Start, use.m_End, kTypeParameter,
                            site.param->const_type ? kReadonly : 0u});
        }
      }
    }
  }
  // Raw `"""` text (D561) may span lines: one string token per line piece (no
  // client is assumed to support multiline tokens). Other literals stay with
  // the grammars.
  const auto string_lines = [&](size_t from, size_t until) {
    for (auto start = from; start < until;) {
      auto end = text.find('\n', start);
      end = end == std::string::npos || end > until ? until : end;
      auto piece_end = end;
      if (piece_end > start && text[piece_end - 1] == '\r') {
        --piece_end;
      }
      if (piece_end > start) {
        tokens.push_back({start, piece_end, kString, 0});
      }
      start = end + 1;
    }
  };
  // `$"` / `$"""` (c-lsp-interp): the literal parts are string tokens (`{{` /
  // `}}` stay text), hole expressions are left to the checker's references like
  // normal code; text literals inside a hole are strings and nested `$"`
  // literals split the same way (a work list, not recursion: nesting is bounded
  // only by the parser's stack-derived limit).
  std::unique_ptr<Source> scratch;
  std::vector<Span> literals;
  for (const auto& token : analysis->layout.tokens) {
    if (token.kind != Agni::Token::kText || token.span.m_End > text.size()) {
      continue;
    }
    if (!token.text.starts_with('$')) {
      if (token.text.starts_with("\"\"\"")) {
        string_lines(token.span.m_Start, token.span.m_End);  // raw text (D561)
      }
      continue;
    }
    if (!scratch) {
      scratch = std::make_unique<Source>();
      scratch->m_Text =
          text;  // scans report into a Source: never the analysis' own
    }
    literals.push_back(token.span);
    while (!literals.empty()) {
      const auto literal = literals.back();
      literals.pop_back();
      std::vector<InterpolationHole> holes;
      if (!TryInterpolationHoles(*scratch, literal.m_Start, holes)) {
        scratch->m_Diagnostics.clear();
        string_lines(literal.m_Start, literal.m_End);
        continue;
      }
      auto hole_from = literal.m_Start;
      for (const auto& hole : holes) {
        string_lines(hole_from, hole.open);
        std::vector<Agni::Token> inner;
        if (!TryLexInterpolationHole(*scratch, hole.open + 1, hole.split,
                                     inner)) {
          inner.clear();
          scratch->m_Diagnostics.clear();
        }
        for (const auto& part : inner) {
          if (part.kind != Agni::Token::kText || part.span.m_End > hole.split) {
            continue;
          }
          if (part.text.starts_with('$')) {
            literals.push_back(part.span);
          } else {
            string_lines(part.span.m_Start, part.span.m_End);
          }
        }
        hole_from = hole.close + 1;
      }
      string_lines(hole_from, literal.m_End);
    }
  }
  // Sorted, one token per identifier: the first recorded wins at a start,
  // overlaps dropped.
  std::stable_sort(
      tokens.begin(), tokens.end(),
      [](const Token& a, const Token& b) { return a.start < b.start; });
  const LineIndex lines(text);
  std::vector<uint32_t> data;
  size_t previous_end = 0, kept = 0;
  int64_t line = 0, character = 0;
  bool truncated = false;
  for (const auto& token : tokens) {
    if ((kept && token.start < previous_end) || token.end <= from ||
        token.start >= to) {
      continue;
    }
    if (kept == semantic_token_cap_) {
      truncated = true;
      break;
    }
    const auto start = lines.Position(token.start, utf8_);
    const auto end = lines.Position(token.end, utf8_);
    const auto at_line = *start.IntegerAt("line");
    const auto at_character = *start.IntegerAt("character");
    if (*end.IntegerAt("line") != at_line) {
      continue;  // identifiers never span lines; defensive
    }
    const auto length = *end.IntegerAt("character") - at_character;
    data.push_back(static_cast<uint32_t>(at_line - line));
    data.push_back(static_cast<uint32_t>(
        at_line == line ? at_character - character : at_character));
    data.push_back(static_cast<uint32_t>(length));
    data.push_back(token.type);
    data.push_back(token.modifiers);
    line = at_line;
    character = at_character;
    previous_end = token.end;
    ++kept;
  }
  // D368: every cut counts, but the notice shows once per document version
  // (full, delta and range requests come per keystroke / scroll).
  if (truncated) {
    ++stats_.truncated_responses;
    if (std::exchange(document.tokens_cut_noted, document.version) !=
        document.version) {
      ShowMessage(2, "Agni semantic tokens cut at " +
                         std::to_string(semantic_token_cap_) + " tokens for " +
                         document.uri);
    }
  }
  return data;
}
namespace {
Json Encoded(const std::vector<uint32_t>& data, size_t from = 0,
             size_t to = SIZE_MAX) {
  auto result = Json::Array();
  for (size_t i = from; i < std::min(to, data.size()); ++i) {
    result.Push(Json::Number(static_cast<int64_t>(data[i])));
  }
  return result;
}
}  // namespace
Json Server::SemanticTokensFull(Document& document) {
  auto data = SemanticData(document, 0, SIZE_MAX);
  if (!data) {
    return {};
  }
  // One resultId per document (D251): the latest full / delta answer replaces
  // the last.
  document.tokens_id = std::to_string(++token_results_);
  document.tokens = std::move(*data);
  return Json::Object()
      .Set("resultId", Json::String(document.tokens_id))
      .Set("data", Encoded(document.tokens));
}
Json Server::SemanticTokensDelta(Document& document, const Json& params) {
  const auto* previous = params.StringAt("previousResultId");
  // Client ids are only compared, never trusted (history.md#editor-tooling-r3
  // "Security"): an unknown or older id answers the full stream.
  if (!previous || document.tokens_id.empty() ||
      *previous != document.tokens_id) {
    return SemanticTokensFull(document);
  }
  auto data = SemanticData(document, 0, SIZE_MAX);
  if (!data) {
    return {};
  }
  const auto& old = document.tokens;
  size_t prefix = 0;
  while (prefix < old.size() && prefix < data->size() &&
         old[prefix] == (*data)[prefix]) {
    ++prefix;
  }
  size_t suffix = 0;
  while (suffix < old.size() - prefix && suffix < data->size() - prefix &&
         old[old.size() - 1 - suffix] == (*data)[data->size() - 1 - suffix]) {
    ++suffix;
  }
  auto edits = Json::Array();
  if (prefix != old.size() || prefix != data->size()) {
    edits.Push(Json::Object()
                   .Set("start", Json::Number(static_cast<int64_t>(prefix)))
                   .Set("deleteCount", Json::Number(static_cast<int64_t>(
                                           old.size() - prefix - suffix)))
                   .Set("data", Encoded(*data, prefix, data->size() - suffix)));
  }
  document.tokens_id = std::to_string(++token_results_);
  document.tokens = std::move(*data);
  return Json::Object()
      .Set("resultId", Json::String(document.tokens_id))
      .Set("edits", std::move(edits));
}
Json Server::SemanticTokensRange(Document& document, const Json& params) {
  auto* analysis = Current(document);
  if (!analysis) {
    return {};
  }
  const LineIndex lines(analysis->source->m_Text);
  const auto* range = params.Get("range");
  const auto from = lines.Offset(range->Get("start"), utf8_);
  const auto to = lines.Offset(range->Get("end"), utf8_);
  if (!from || !to || *to < *from) {
    return Json::Object().Set("data", Json::Array());
  }
  auto data = SemanticData(document, *from, *to);
  if (!data) {
    return {};
  }
  return Json::Object().Set("data", Encoded(*data));
}
}  // namespace Agni::lsp
