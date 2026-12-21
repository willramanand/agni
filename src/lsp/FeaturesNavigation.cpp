// textDocument/hover and textDocument/definition.
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "doc/Model.hpp"
#include "ffi/bind_c/BindC.hpp"
#include "lsp/NavigationConformance.hpp"
#include "lsp/NavigationGenerics.hpp"
#include "lsp/NavigationOwnership.hpp"
#include "lsp/Bounds.hpp"
#include "lsp/Docs.hpp"
#include "lsp/Documents.hpp"
#include "lsp/IntervalIndex.hpp"
#include "lsp/Positions.hpp"
#include "lsp/ProjectNavigation.hpp"
#include "lsp/Server.hpp"
#include "lsp/Systems.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "protocol/Json.hpp"
#include "source/Span.hpp"
#include "support/ToolName.hpp"
#include "syntax/PathSpans.hpp"
#include "syntax/Token.hpp"

namespace Agni::lsp {
using Agni::Protocol::Json;
// Interval indexes over this document's references and type paths, built once
// per analysis.
void Server::IndexPositions(Analysis& analysis) {
  if (analysis.reference_spans) {
    return;
  }
  std::vector<IntervalIndex::Entry> references;
  for (size_t i = 0; i < analysis.index.m_References.size(); ++i) {
    const auto& reference = analysis.index.m_References[i];
    if (reference.m_File == analysis.source->m_Path) {
      references.push_back({reference.m_Span.m_Start, reference.m_Span.m_End, i});
    }
  }
  std::vector<IntervalIndex::Entry> type_paths;
  type_paths.reserve(analysis.layout.m_TypePaths.size());
  for (size_t i = 0; i < analysis.layout.m_TypePaths.size(); ++i) {
    type_paths.push_back({analysis.layout.m_TypePaths[i].m_Start,
                          analysis.layout.m_TypePaths[i].m_End, i});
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
  if (!analysis.program || analysis.program->m_Units.empty()) {
    return std::nullopt;
  }
  const auto scan = [&](const std::vector<UserAnnotation>& list)
      -> std::optional<std::pair<Span, std::string>> {
    for (const auto& ua : list) {
      const Span span = full_span ? ua.m_Span : ua.m_PathSpan;
      if (!ua.m_DisplayValue.empty() && span.m_Start <= offset &&
          offset < span.m_End) {
        return std::pair{span, ua.m_DisplayValue};
      }
    }
    return std::nullopt;
  };
  const auto& mod = analysis.program->m_Units[0]->m_Module;
  for (const auto& s : mod.m_Structures) {
    if (auto v = scan(s.m_UserAnnotations)) {
      return v;
    }
    for (const auto& f : s.m_Fields) {
      if (auto v = scan(f.m_UserAnnotations)) {
        return v;
      }
    }
  }
  for (const auto& e : mod.m_Enumerations) {
    if (auto v = scan(e.m_UserAnnotations)) {
      return v;
    }
    for (const auto& var : e.m_Variants) {
      if (auto v = scan(var.m_UserAnnotations)) {
        return v;
      }
      for (const auto& f : var.m_Fields) {
        if (auto v = scan(f.m_UserAnnotations)) {
          return v;
        }
      }
    }
  }
  for (const auto& fn : mod.m_Functions) {
    if (auto v = scan(fn.m_UserAnnotations)) {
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
    const auto& reference = analysis.index.m_References[i];
    if (!best || reference.m_Span.m_End - reference.m_Span.m_Start <
                     best->m_Span.m_End - best->m_Span.m_Start) {
      best = &reference;
    }
  }
  if (best) {
    return *best;
  }
  if (!analysis.program || analysis.program->m_Units.empty()) {
    return {};
  }
  const auto& text = analysis.source->m_Text;
  for (const auto path : analysis.type_path_spans->Containing(offset)) {
    const auto& type_path = analysis.layout.m_TypePaths[path];
    const auto segments = PathSpans(text, type_path.m_Start, type_path.m_End);
    std::string name;
    for (size_t i = 0; i < segments.size(); ++i) {
      name += (i ? "." : "") + text.substr(segments[i].m_Start,
                                           segments[i].m_End - segments[i].m_Start);
      if (offset < segments[i].m_Start || offset > segments[i].m_End) {
        continue;
      }
      std::optional<SymbolReference> found;
      const auto& unit = *analysis.program->m_Units[0];
      if (i + 1 == segments.size()) {
        found = ResolveTypeReference(*analysis.program, 0, name);
      } else if (auto module = unit.m_Imports.find(name);
                 module != unit.m_Imports.end()) {
        found = DescribeModule(*analysis.program->m_Units.at(module->second));
      }
      if (found) {
        found->m_File = analysis.source->m_Path;
        found->m_Span = segments[i];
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
  auto found = ResolveTypeReference(*analysis.program, 0, word->owner);
  if (found) {
    found->m_File = analysis.source->m_Path;
    found->m_Span = word->span;
  }
  return found;
}
namespace {
// c-raw-mem-ed4: `Self` inside a method (D482) and the target of `drop fn
// Holder(..)` (D480) name the owning struct / enum; the checker records no link
// for either spelling.
std::optional<OwnerWord> FindOwnerWord(const Analysis& analysis,
                                       size_t offset) {
  if (!analysis.program || analysis.program->m_Units.empty()) {
    return std::nullopt;
  }
  const auto& tokens = analysis.layout.m_Tokens;
  const auto at = std::partition_point(
      tokens.begin(), tokens.end(),
      [&](const Token& token) { return token.m_Span.m_End < offset; });
  if (at == tokens.end() || at->m_Span.m_Start > offset ||
      at->m_Kind != Token::Kind::Word) {
    return std::nullopt;
  }
  OwnerWord word{at->m_Span, "", at->m_Text == "Self"};
  if (word.self) {
    for (const auto& function : analysis.program->m_Units[0]->m_Module.m_Functions) {
      if (function.m_Span.m_Start <= offset && offset < function.m_Span.m_End) {
        const auto dot = function.m_Name.find('.');
        word.owner = !function.m_DestructorTarget.empty()
                         ? function.m_DestructorTarget
                     : dot != std::string::npos ? function.m_Name.substr(0, dot)
                                                : std::string();
        break;
      }
    }
  } else if (at - tokens.begin() >= 2 && at[-1].m_Text == "fn" &&
             at[-2].m_Text == "drop") {
    word.owner = at->m_Text;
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
// D262 / R2 / layout site hovers live in NavigationSites.cpp.
Json Server::Hover(Document& document, const Json& params) {
  if (auto ui = ProjectRequest(document, params, NavigationKind::kHover)) {
    return std::move(*ui);
  }
  auto* analysis = Current(document);
  if (!analysis) {
    return {};
  }
  const LineIndex lines(analysis->source->m_Text);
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
        if (span.m_Start <= *offset && *offset < span.m_End) {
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
  auto detail = std::move(found->m_Detail);
  // `///` lines above the declaration (D234), after the code block; not for a
  // local.
  std::string documentation;
  if (found->m_Kind != SymbolReference::Kind::Local &&
      found->m_Declaration.m_End > found->m_Declaration.m_Start) {
    if (const auto* owner = UnitText(*analysis, found->m_Target)) {
      Docs docs;
      documentation = docs(*owner, found->m_Declaration);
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
      word && found->m_Span.m_Start == word->span.m_Start &&
      (found->m_Kind == SymbolReference::Kind::Structure ||
       found->m_Kind == SymbolReference::Kind::Enumeration)) {
    std::string owner_params;
    const auto& text = analysis->source->m_Text;
    if (found->m_Target == analysis->source->m_Path &&
        found->m_Declaration.m_End < text.size() &&
        text[found->m_Declaration.m_End] == '<') {
      // The `>` matching the list's `<`: a nested bound (`<T: Show<u8>>`) keeps
      // its own `>` (c-debt-batch2). Parser tokens (c-debt-batch3): comments
      // are no tokens; a declaration list keeps a nested `>>` joined, so each
      // leading `>` closes one level.
      auto close = std::string::npos;
      const auto limit = std::min(text.size(), found->m_Declaration.m_End + 201);
      const auto& lexed = analysis->layout.m_Tokens;
      size_t depth = 0;
      for (auto t = std::partition_point(lexed.begin(), lexed.end(),
                                         [&](const Agni::Token& token) {
                                           return token.m_Span.m_Start <
                                                  found->m_Declaration.m_End;
                                         });
           t != lexed.end() && t->m_Span.m_Start < limit &&
           close == std::string::npos;
           ++t) {
        if (t->m_Kind != Agni::Token::Kind::Symbol) {
          continue;
        }
        if (t->m_Text == "<") {
          ++depth;
        }
        // `>=` / `>>=` in a default (`<N: usize = A >= B>`) compare, never
        // close.
        if (t->m_Text.find_first_not_of('>') != std::string::npos) {
          continue;
        }
        for (size_t i = 0; i < t->m_Text.size() && t->m_Text[i] == '>' && depth > 0;
             ++i) {
          if (--depth == 0) {
            close = t->m_Span.m_Start + i;
            break;
          }
        }
      }
      if (close != std::string::npos) {
        owner_params = text.substr(found->m_Declaration.m_End,
                                   close + 1 - found->m_Declaration.m_End);
      }
    }
    const auto note = OwnerWordNote(*word, owner_params);
    documentation =
        note + (documentation.empty() ? "" : "\n\n" + documentation);
  }
  // IS1 C3: `fn T.m` meeting a requirement says which (`satisfies
  // Drawable.draw`). L5.4: derived contract card (`alloc`, `panics`, `blocks`,
  // `thread`) for hovered functions.
  if (analysis->program && (found->m_Kind == SymbolReference::Kind::Method ||
                            found->m_Kind == SymbolReference::Kind::Function)) {
    std::string met;
    std::optional<Doc::ContractCard> hovered_contract;
    for (const auto& unit : analysis->program->m_Units) {
      if (unit->m_Source->m_Path != found->m_Target) {
        continue;
      }
      for (const auto& function : unit->m_Module.m_Functions) {
        const auto at = Describe(*unit, function).m_Declaration;
        if (at.m_Start != found->m_Declaration.m_Start ||
            at.m_End != found->m_Declaration.m_End) {
          continue;
        }
        if (!hovered_contract && function.m_PublicSymbol) {
          hovered_contract =
              Doc::DeriveContract(*analysis->program, *unit, function);
        }
        for (const auto& text :
             SatisfiedRequirements(*analysis->program, *unit, function)) {
          met += (met.empty() ? "" : ", ") + ("`" + text + "`");
        }
      }
      if (!hovered_contract) {
        for (const auto& iface : unit->m_Module.m_Interfaces) {
          if (!iface.m_PublicSymbol) {
            continue;
          }
          for (const auto& req : iface.m_Requirements) {
            const auto at = Describe(*unit, req).m_Declaration;
            if (at.m_Start == found->m_Declaration.m_Start &&
                at.m_End == found->m_Declaration.m_End) {
              auto card = Doc::DeriveSignatureContract(*analysis->program, req);
              if (iface.m_Name == "Allocator") {
                card.m_Alloc = Doc::ContractLevel::May;
              } else if (iface.m_Name == "Read" || iface.m_Name == "Write" ||
                         iface.m_Name == "Flush" || iface.m_Name == "Seek") {
                card.m_Blocks = Doc::ContractLevel::May;
                card.m_Panics = Doc::ContractLevel::May;
              } else if (iface.m_Name != "Eq" && iface.m_Name != "Order" &&
                         iface.m_Name != "Hash" && iface.m_Name != "Describe" &&
                         iface.m_Name != "Copy" && iface.m_Name != "Operation") {
                card.m_Panics = Doc::ContractLevel::May;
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
          "Contract: " + Doc::ContractSummaryText(*hovered_contract);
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
    for (const auto& unit : analysis->program->m_Units) {
      if (unit->m_Source->m_Path != found->m_Target ||
          !unit->m_PackageId.starts_with("c_import_")) {
        continue;
      }
      const auto& text = unit->m_Source->m_Text;
      const auto cli = k_ToolName;
      std::string marker = "C import (" + std::string(cli) + " bind-c).";
      constexpr auto kPrefix = BindC::k_BannerAgni;
      const auto start = kPrefix.size() + BindC::k_BannerFrom.size();
      if (text.starts_with(kPrefix) &&
          text.compare(kPrefix.size(), BindC::k_BannerFrom.size(),
                       BindC::k_BannerFrom) == 0) {
        const auto end = text.find(BindC::k_BannerEnd, start);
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
  if (!found->m_DerefNote.empty()) {
    documentation = found->m_DerefNote +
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
      .Set("range", lines.Range(found->m_Span, utf8_));
}
Json Server::Definition(Document& document, const Json& params) {
  if (auto ui = ProjectRequest(document, params, NavigationKind::kDefinition)) {
    return std::move(*ui);
  }
  auto* analysis = Current(document);
  if (!analysis) {
    return {};
  }
  const LineIndex lines(analysis->source->m_Text);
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
      where.m_File = analysis->source->m_Path;
      where.m_Bytes = hit->site.param->m_Span;
      if (hit->projection) {
        const auto& text = analysis->source->m_Text;
        const auto name = std::string_view(text).substr(
            hit->projection->m_Start,
            hit->projection->m_End - hit->projection->m_Start);
        const auto bound = BoundDeclaring(*analysis->program, *hit->unit,
                                          *hit->site.param, name);
        if (!bound.type) {
          return {};
        }
        where.m_File = bound.file;
        where.m_Bytes = bound.type->m_Span;
      }
      return LocationJson(*analysis, where);
    }
    return {};
  }
  if (found->m_Target.empty()) {
    return {};
  }
  Location where;
  where.m_File = found->m_Target;
  where.m_Bytes = found->m_Declaration;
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
  auto line = found.m_Detail.substr(found.m_Detail.rfind('\n') + 1);
  switch (found.m_Kind) {
    case SymbolReference::Kind::Local:
    case SymbolReference::Kind::Field:
    case SymbolReference::Kind::Constant: {
      const auto colon = line.find(": ");
      return colon == std::string::npos ? std::string()
                                        : line.substr(colon + 2);
    }
    case SymbolReference::Kind::Function:
    case SymbolReference::Kind::Method: {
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
  const LineIndex lines(analysis->source->m_Text);
  const auto offset = lines.Offset(params.Get("position"), utf8_);
  if (!offset) {
    return {};
  }
  auto found = ResolveAt(*analysis, *offset);
  if (!found) {
    return {};
  }
  Location where;
  if (found->m_Kind == SymbolReference::Kind::Structure ||
      found->m_Kind == SymbolReference::Kind::Enumeration ||
      found->m_Kind == SymbolReference::Kind::Alias) {
    where.m_File = found->m_Target;
    where.m_Bytes = found->m_Declaration;
    return found->m_Target.empty() ? Json() : LocationJson(*analysis, where);
  }
  const auto type = DetailType(*found);
  auto& program = *analysis->program;
  if (type.empty() || !program.m_Structures || !program.m_Enumerations) {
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
    for (const auto& [key, structure] : *program.m_Structures) {
      if (structure->m_Tuple) {
        continue;
      }
      if (DisplayName(key) == word) {
        module = structure->m_ModuleName;
        name = key.substr(module.size() + 1);
      }
    }
    for (const auto& [key, enumeration] : *program.m_Enumerations) {
      if (module.empty() && DisplayName(key) == word) {
        module = enumeration->m_ModuleName;
        name = key.substr(module.size() + 1);
      }
    }
    if (module.empty()) {
      continue;
    }
    for (size_t unit = 0; unit < program.m_Units.size(); ++unit) {
      if (program.m_Units[unit]->m_Module.m_Name != module) {
        continue;
      }
      if (const auto type_reference =
              ResolveTypeReference(program, unit, name);
          type_reference && !type_reference->m_Target.empty()) {
        where.m_File = type_reference->m_Target;
        where.m_Bytes = type_reference->m_Declaration;
        return LocationJson(*analysis, where);
      }
    }
  }
  return {};
}
}  // namespace Agni::lsp
