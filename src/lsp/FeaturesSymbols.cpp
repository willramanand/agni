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

namespace Agni::Lsp
{
using Agni::Protocol::Json;
auto Server::Symbol(const std::string& name, int kind, const std::string& detail, const LineIndex& lines, Span range,
                    Span selection, bool utf8Positions) -> Json
{
    if (selection.m_End <= selection.m_Start || selection.m_Start < range.m_Start || selection.m_End > range.m_End)
    {
        selection = {range.m_Start, range.m_Start};
    }
    auto result = Json::Object()
                      .Set("name", Json::String(name))
                      .Set("kind", Json::Number(kind))
                      .Set("range", lines.Range(range, utf8Positions))
                      .Set("selectionRange", lines.Range(selection, utf8Positions));
    if (!detail.empty())
    {
        result.Set("detail", Json::String(detail));
    }
    return result;
}
auto Server::DocumentSymbols(Document& document) const -> Json
{
    Source source{DisplayPath(document.m_Path), document.m_Text, {}};
    Module module;
    if (!TryValidateLexParse(source, nullptr, {}, module))
    {
        // No syntax tree for this text: keep the outline of the last text that
        // parsed, so it does not flicker away mid-edit (D227; its ranges may trail
        // the edit).
        return document.m_Symbols ? *document.m_Symbols : Json::Array();
    }
    const auto& text = document.m_Text;
    const LineIndex k_Lines(text);
    std::map<std::string, Json> structures;
    std::vector<std::string> structureOrder;
    auto symbols = Json::Array();
    for (const auto& structure : module.m_Structures)
    {
        const auto k_Names = KeywordPath(text, structure.m_Span, "struct");
        auto item = Symbol(structure.m_Name, 23, "", k_Lines, structure.m_Span,
                           k_Names.empty() ? Span{} : k_Names.front(), m_Utf8);
        auto children = Json::Array();
        for (const auto& field : structure.m_Fields)
        {
            children.Push(Symbol(field.m_Name, 8, DisplayType(field.m_Type), k_Lines, field.m_Span,
                                 IdentifierSpan(text, field.m_Span, field.m_Name), m_Utf8));
        }
        item.Set("children", std::move(children));
        structureOrder.push_back(structure.m_Name);
        structures.emplace(structure.m_Name, std::move(item));
    }
    // c-c5g-ed (D486, D-C101): enums are built before functions so `drop fn
    // Opt(..)` nests under its enum as `drop`, like a struct destructor.
    std::map<std::string, Json> enumerations;
    std::vector<std::string> enumerationOrder;
    for (const auto& enumeration : module.m_Enumerations)
    {
        const auto k_Names = KeywordPath(text, enumeration.m_Span, "enum");
        auto item = Symbol(enumeration.m_Name, 10, "", k_Lines, enumeration.m_Span,
                           k_Names.empty() ? Span{} : k_Names.front(), m_Utf8);
        auto children = Json::Array();
        for (const auto& variant : enumeration.m_Variants)
        {
            children.Push(Symbol(variant.m_Name, 22, "", k_Lines, variant.m_Span,
                                 IdentifierSpan(text, variant.m_Span, variant.m_Name), m_Utf8));
        }
        item.Set("children", std::move(children));
        enumerationOrder.push_back(enumeration.m_Name);
        enumerations.emplace(enumeration.m_Name, std::move(item));
    }
    for (const auto& function : module.m_Functions)
    {
        if (function.m_Test)
        {
            // L3 (D637): the outline shows `test "name"`, selected at the `test`
            // keyword.
            const Span k_Keyword{function.m_Span.m_Start, function.m_Span.m_Start + 4};
            symbols.Push(Symbol("test \"" + function.m_TestName + '"', 12,
                                function.m_TestPanics.empty() ? "test" : "test panics " + function.m_TestPanics,
                                k_Lines, function.m_Span, k_Keyword, m_Utf8));
            continue;
        }
        const auto k_Names = KeywordPath(text, function.m_Span, "fn");
        if (!function.m_DestructorTarget.empty())
        {
            // c-raw-mem-ed4: `drop fn Holder(..)` nests under its struct as `drop`
            // (D480: a generic struct's destructor runs per instance).
            auto owner = structures.find(function.m_DestructorTarget);
            if (owner == structures.end())
            {
                owner = enumerations.find(function.m_DestructorTarget);
                if (owner == enumerations.end())
                {
                    continue;
                }
            }
            auto rebuilt = Json::Array();
            if (const auto* existing = owner->second.Get("children"))
            {
                for (const auto& child : existing->Items())
                {
                    rebuilt.Push(child);
                }
            }
            rebuilt.Push(Symbol("drop", 6, "drop fn " + function.m_DestructorTarget, k_Lines, function.m_Span,
                                k_Names.empty() ? Span{} : k_Names.back(), m_Utf8));
            owner->second.Set("children", std::move(rebuilt));
            continue;
        }
        const auto k_Dot = function.m_Name.find('.');
        // A placeholder's signature did not parse (D227): no detail to show.
        const auto k_Detail = function.m_Placeholder ? std::string() : DisplayFunction(function, document.m_Text);
        if (k_Dot != std::string::npos)
        {
            const auto k_Owner = structures.find(function.m_Name.substr(0, k_Dot));
            auto item = Symbol(function.m_Name.substr(k_Dot + 1), 6, k_Detail, k_Lines, function.m_Span,
                               k_Names.empty() ? Span{} : k_Names.back(), m_Utf8);
            if (k_Owner != structures.end())
            {
                // Children are rebuilt below; Json exposes no mutable element access.
                auto rebuilt = Json::Array();
                if (const auto* existing = k_Owner->second.Get("children"))
                {
                    for (const auto& child : existing->Items())
                    {
                        rebuilt.Push(child);
                    }
                }
                rebuilt.Push(std::move(item));
                k_Owner->second.Set("children", std::move(rebuilt));
            }
            else
            {
                item = Symbol(function.m_Name, 6, k_Detail, k_Lines, function.m_Span,
                              k_Names.empty() ? Span{} : k_Names.back(), m_Utf8);
                symbols.Push(std::move(item));
            }
            continue;
        }
        symbols.Push(Symbol(function.m_Name, 12, k_Detail, k_Lines, function.m_Span,
                            k_Names.empty() ? Span{} : k_Names.back(), m_Utf8));
    }
    for (const auto& name : enumerationOrder)
    {
        symbols.Push(std::move(enumerations.at(name)));
    }
    for (const auto& constant : module.m_Constants)
    {
        if (constant.m_Name.starts_with('$'))
        {
            continue; // RF1.a: a field default's hidden constant
        }
        const auto k_Names = KeywordPath(text, constant.m_Span, "const");
        symbols.Push(Symbol(constant.m_Name, 14, DisplayType(constant.m_Type), k_Lines, constant.m_Span,
                            k_Names.empty() ? Span{} : k_Names.front(), m_Utf8));
    }
    // Module storage (`static`, `thread_local static`, module / extern `let` /
    // `var`): Variable.
    for (const auto& global : module.m_Globals)
    {
        const char* keyword = global.m_IsStatic ? "static" : global.m_MutableBinding ? "var" : "let";
        const auto k_Names = KeywordPath(text, global.m_Span, keyword);
        const auto& shown = global.m_Annotation ? *global.m_Annotation : global.m_Type;
        symbols.Push(Symbol(global.m_Name, 13, DisplayType(shown), k_Lines, global.m_Span,
                            k_Names.empty() ? Span{} : k_Names.front(), m_Utf8));
    }
    // IS1 C3: conformance statements (`u32 impl Hash;`, kind Interface, named by
    // the line) and associated definitions (`type T.Name = X;`, kind
    // TypeParameter, named `T.Name`).
    for (const auto& c : module.m_Conformances)
    {
        if (!c.m_Statement || c.m_TargetSpan.m_End <= c.m_TargetSpan.m_Start)
        {
            continue;
        }
        const auto k_Semicolon = text.find(';', c.m_Span.m_End);
        const Span k_Range{c.m_TargetSpan.m_Start, k_Semicolon == std::string::npos ? c.m_Span.m_End : k_Semicolon + 1};
        symbols.Push(Symbol(DisplayType(c.m_Target) + " impl " + DisplayType(c.m_InterfaceType), 11, "", k_Lines,
                            k_Range, c.m_TargetSpan, m_Utf8));
    }
    for (const auto& definition : module.m_AssociatedDefinitions)
    {
        const auto k_Equals = text.find('=', definition.m_Span.m_Start);
        Span name{};
        if (k_Equals != std::string::npos && k_Equals < definition.m_Span.m_End)
        {
            auto stop = k_Equals;
            while (stop > definition.m_Span.m_Start && std::isspace(static_cast<unsigned char>(text[stop - 1])))
            {
                --stop;
            }
            name = {stop - std::min(stop - definition.m_Span.m_Start, definition.m_Name.size()), stop};
        }
        const std::string_view k_AssocSep = module.m_LanguageMode == LanguageMode::Beta2026 ? "::" : ".";
        symbols.Push(Symbol(DisplayType(definition.m_Owner) + std::string(k_AssocSep) + definition.m_Name, 26,
                            "= " + DisplayType(definition.m_Type), k_Lines, definition.m_Span, name, m_Utf8));
    }
    // c-static-assert-ed3: module-level `static_assert(cond, "message");` items,
    // named by their message (the condition is often long), kind Constant like a
    // const item.
    for (const auto& item : module.m_StaticAsserts)
    {
        const auto& assertion = item.m_Expr;
        if (!assertion)
        {
            continue;
        }
        std::string detail;
        if (assertion->m_Args.size() == 2 && assertion->m_Args[1] &&
            assertion->m_Args[1]->m_Literal == Expr::Literal::Text)
        {
            detail = "\"" + assertion->m_Args[1]->m_Text + "\"";
        }
        const auto k_Start = assertion->m_Span.m_Start;
        const Span k_Keyword =
            text.compare(k_Start, 13, "static_assert") == 0 ? Span{k_Start, k_Start + 13} : Span{k_Start, k_Start};
        symbols.Push(Symbol("static_assert", 14, detail, k_Lines, assertion->m_Span, k_Keyword, m_Utf8));
    }
    for (const auto& name : structureOrder)
    {
        symbols.Push(std::move(structures.at(name)));
    }
    const auto k_ModuleNames = KeywordPath(text, {0, text.size()}, "module");
    const Span k_ModuleName =
        k_ModuleNames.empty() ? Span{} : Span{k_ModuleNames.front().m_Start, k_ModuleNames.back().m_End};
    auto root = Symbol(DisplayType(Type{module.m_Name}), 2, "", k_Lines, {0, text.size()}, k_ModuleName, m_Utf8);
    root.Set("children", std::move(symbols));
    document.m_Symbols = Json::Array().Push(std::move(root));
    return *document.m_Symbols;
}
} // namespace Agni::Lsp
