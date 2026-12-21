// textDocument/documentSymbol (syntax only).
#include <algorithm>
#include <cctype>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Server.hpp"
#include "model/Display.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "protocol/Json.hpp"
#include "source/Span.hpp"
#include "syntax/Parser.hpp"
#include "syntax/PathSpans.hpp"

namespace Agni::lsp {
using Agni::Protocol::Json;
Json Server::Symbol(const std::string& name, int kind,
                    const std::string& detail, const LineIndex& lines,
                    Span range, Span selection, bool utf8_positions) {
  if (selection.m_End <= selection.m_Start || selection.m_Start < range.m_Start ||
      selection.m_End > range.m_End) {
    selection = {range.m_Start, range.m_Start};
  }
  auto result =
      Json::Object()
          .Set("name", Json::String(name))
          .Set("kind", Json::Number(kind))
          .Set("range", lines.Range(range, utf8_positions))
          .Set("selectionRange", lines.Range(selection, utf8_positions));
  if (!detail.empty()) {
    result.Set("detail", Json::String(detail));
  }
  return result;
}
Json Server::DocumentSymbols(Document& document) const {
  Source source{DisplayPath(document.path), document.text, {}};
  Module module;
  if (!TryValidateLexParse(source, nullptr, {}, module)) {
    // No syntax tree for this text: keep the outline of the last text that
    // parsed, so it does not flicker away mid-edit (D227; its ranges may trail
    // the edit).
    return document.symbols ? *document.symbols : Json::Array();
  }
  const auto& text = document.text;
  const LineIndex lines(text);
  std::map<std::string, Json> structures;
  std::vector<std::string> structure_order;
  auto symbols = Json::Array();
  for (const auto& structure : module.m_Structures) {
    const auto names = KeywordPath(text, structure.m_Span, "struct");
    auto item = Symbol(structure.m_Name, 23, "", lines, structure.m_Span,
                       names.empty() ? Span{} : names.front(), utf8_);
    auto children = Json::Array();
    for (const auto& field : structure.m_Fields) {
      children.Push(
          Symbol(field.m_Name, 8, DisplayType(field.m_Type), lines, field.m_Span,
                 IdentifierSpan(text, field.m_Span, field.m_Name), utf8_));
    }
    item.Set("children", std::move(children));
    structure_order.push_back(structure.m_Name);
    structures.emplace(structure.m_Name, std::move(item));
  }
  // c-c5g-ed (D486, D-C101): enums are built before functions so `drop fn
  // Opt(..)` nests under its enum as `drop`, like a struct destructor.
  std::map<std::string, Json> enumerations;
  std::vector<std::string> enumeration_order;
  for (const auto& enumeration : module.m_Enumerations) {
    const auto names = KeywordPath(text, enumeration.m_Span, "enum");
    auto item = Symbol(enumeration.m_Name, 10, "", lines, enumeration.m_Span,
                       names.empty() ? Span{} : names.front(), utf8_);
    auto children = Json::Array();
    for (const auto& variant : enumeration.m_Variants) {
      children.Push(Symbol(variant.m_Name, 22, "", lines, variant.m_Span,
                           IdentifierSpan(text, variant.m_Span, variant.m_Name),
                           utf8_));
    }
    item.Set("children", std::move(children));
    enumeration_order.push_back(enumeration.m_Name);
    enumerations.emplace(enumeration.m_Name, std::move(item));
  }
  for (const auto& function : module.m_Functions) {
    if (function.m_Test) {
      // L3 (D637): the outline shows `test "name"`, selected at the `test`
      // keyword.
      const Span keyword{function.m_Span.m_Start, function.m_Span.m_Start + 4};
      symbols.Push(Symbol("test \"" + function.m_TestName + '"', 12,
                          function.m_TestPanics.empty()
                              ? "test"
                              : "test panics " + function.m_TestPanics,
                          lines, function.m_Span, keyword, utf8_));
      continue;
    }
    const auto names = KeywordPath(text, function.m_Span, "fn");
    if (!function.m_DestructorTarget.empty()) {
      // c-raw-mem-ed4: `drop fn Holder(..)` nests under its struct as `drop`
      // (D480: a generic struct's destructor runs per instance).
      auto owner = structures.find(function.m_DestructorTarget);
      if (owner == structures.end()) {
        owner = enumerations.find(function.m_DestructorTarget);
        if (owner == enumerations.end()) {
          continue;
        }
      }
      auto rebuilt = Json::Array();
      if (const auto* existing = owner->second.Get("children")) {
        for (const auto& child : existing->Items()) {
          rebuilt.Push(child);
        }
      }
      rebuilt.Push(Symbol("drop", 6, "drop fn " + function.m_DestructorTarget,
                          lines, function.m_Span,
                          names.empty() ? Span{} : names.back(), utf8_));
      owner->second.Set("children", std::move(rebuilt));
      continue;
    }
    const auto dot = function.m_Name.find('.');
    // A placeholder's signature did not parse (D227): no detail to show.
    auto detail =
        function.m_Placeholder ? std::string() : DisplayFunction(function);
    if (dot != std::string::npos) {
      auto owner = structures.find(function.m_Name.substr(0, dot));
      auto item =
          Symbol(function.m_Name.substr(dot + 1), 6, detail, lines, function.m_Span,
                 names.empty() ? Span{} : names.back(), utf8_);
      if (owner != structures.end()) {
        // Children are rebuilt below; Json exposes no mutable element access.
        auto rebuilt = Json::Array();
        if (const auto* existing = owner->second.Get("children")) {
          for (const auto& child : existing->Items()) {
            rebuilt.Push(child);
          }
        }
        rebuilt.Push(std::move(item));
        owner->second.Set("children", std::move(rebuilt));
      } else {
        item = Symbol(function.m_Name, 6, detail, lines, function.m_Span,
                      names.empty() ? Span{} : names.back(), utf8_);
        symbols.Push(std::move(item));
      }
      continue;
    }
    symbols.Push(Symbol(function.m_Name, 12, detail, lines, function.m_Span,
                        names.empty() ? Span{} : names.back(), utf8_));
  }
  for (const auto& name : enumeration_order) {
    symbols.Push(std::move(enumerations.at(name)));
  }
  for (const auto& constant : module.m_Constants) {
    if (constant.m_Name.starts_with('$')) {
      continue;  // RF1.a: a field default's hidden constant
    }
    const auto names = KeywordPath(text, constant.m_Span, "const");
    symbols.Push(Symbol(constant.m_Name, 14, DisplayType(constant.m_Type), lines,
                        constant.m_Span, names.empty() ? Span{} : names.front(),
                        utf8_));
  }
  // Module storage (`static`, `thread_local static`, module / extern `let` /
  // `var`): Variable.
  for (const auto& global : module.m_Globals) {
    const char* keyword = global.m_IsStatic         ? "static"
                          : global.m_MutableBinding ? "var"
                                                   : "let";
    const auto names = KeywordPath(text, global.m_Span, keyword);
    const auto& shown = global.m_Annotation ? *global.m_Annotation : global.m_Type;
    symbols.Push(Symbol(global.m_Name, 13, DisplayType(shown), lines,
                        global.m_Span, names.empty() ? Span{} : names.front(),
                        utf8_));
  }
  // IS1 C3: conformance statements (`u32 impl Hash;`, kind Interface, named by
  // the line) and associated definitions (`type T.Name = X;`, kind
  // TypeParameter, named `T.Name`).
  for (const auto& c : module.m_Conformances) {
    if (!c.m_Statement || c.m_TargetSpan.m_End <= c.m_TargetSpan.m_Start) {
      continue;
    }
    const auto semicolon = text.find(';', c.m_Span.m_End);
    const Span range{c.m_TargetSpan.m_Start, semicolon == std::string::npos
                                              ? c.m_Span.m_End
                                              : semicolon + 1};
    symbols.Push(Symbol(
        DisplayType(c.m_Target) + " impl " + DisplayType(c.m_InterfaceType), 11,
        "", lines, range, c.m_TargetSpan, utf8_));
  }
  for (const auto& definition : module.m_AssociatedDefinitions) {
    const auto equals = text.find('=', definition.m_Span.m_Start);
    Span name{};
    if (equals != std::string::npos && equals < definition.m_Span.m_End) {
      auto stop = equals;
      while (stop > definition.m_Span.m_Start &&
             std::isspace(static_cast<unsigned char>(text[stop - 1]))) {
        --stop;
      }
      name = {
          stop - std::min(stop - definition.m_Span.m_Start, definition.m_Name.size()),
          stop};
    }
    symbols.Push(Symbol(DisplayType(definition.m_Owner) + "." + definition.m_Name,
                        26, "= " + DisplayType(definition.m_Type), lines,
                        definition.m_Span, name, utf8_));
  }
  // c-static-assert-ed3: module-level `static_assert(cond, "message");` items,
  // named by their message (the condition is often long), kind Constant like a
  // const item.
  for (const auto& item : module.m_StaticAsserts) {
    const auto& assertion = item.m_Expr;
    if (!assertion) {
      continue;
    }
    std::string detail;
    if (assertion->m_Args.size() == 2 && assertion->m_Args[1] &&
        assertion->m_Args[1]->m_Literal == Expr::Literal::Text) {
      detail = "\"" + assertion->m_Args[1]->m_Text + "\"";
    }
    const auto start = assertion->m_Span.m_Start;
    const Span keyword = text.compare(start, 13, "static_assert") == 0
                             ? Span{start, start + 13}
                             : Span{start, start};
    symbols.Push(Symbol("static_assert", 14, detail, lines, assertion->m_Span,
                        keyword, utf8_));
  }
  for (const auto& name : structure_order) {
    symbols.Push(std::move(structures.at(name)));
  }
  const auto module_names = KeywordPath(text, {0, text.size()}, "module");
  const Span module_name =
      module_names.empty()
          ? Span{}
          : Span{module_names.front().m_Start, module_names.back().m_End};
  auto root = Symbol(DisplayType(Type{module.m_Name}), 2, "", lines,
                     {0, text.size()}, module_name, utf8_);
  root.Set("children", std::move(symbols));
  document.symbols = Json::Array().Push(std::move(root));
  return *document.symbols;
}
}  // namespace Agni::lsp
