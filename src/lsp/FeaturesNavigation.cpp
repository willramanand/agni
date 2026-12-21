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
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "protocol/Json.hpp"
#include "sema/NameLookup.hpp"
#include "source/Span.hpp"
#include "support/ToolName.hpp"
#include "syntax/PathSpans.hpp"
#include "syntax/Token.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;
// Interval indexes over this document's references and type paths, built once
// per analysis.
void Server::IndexPositions(Analysis& analysis)
{
    if (analysis.m_ReferenceSpans)
    {
        return;
    }
    std::vector<IntervalIndex::Entry> references;
    for (size_t i = 0; i < analysis.m_Index.m_References.size(); ++i)
    {
        const auto& reference = analysis.m_Index.m_References[i];
        if (reference.m_File == analysis.m_Source->m_Path)
        {
            references.push_back({reference.m_Span.m_Start, reference.m_Span.m_End, i});
        }
    }
    std::vector<IntervalIndex::Entry> typePaths;
    typePaths.reserve(analysis.m_Layout.m_TypePaths.size());
    for (size_t i = 0; i < analysis.m_Layout.m_TypePaths.size(); ++i)
    {
        typePaths.push_back({analysis.m_Layout.m_TypePaths[i].m_Start, analysis.m_Layout.m_TypePaths[i].m_End, i});
    }
    analysis.m_ReferenceSpans.emplace(std::move(references));
    analysis.m_TypePathSpans.emplace(std::move(typePaths));
    ++m_Stats.m_PositionIndexes;
}
namespace
{
// c-raw-mem-ed4: a `Self` / `drop fn` target word and the struct / enum it
// names.
struct OwnerWord
{
    Span m_Span;
    std::string m_Owner;
    bool m_Self = false;
};
auto FindOwnerWord(const Analysis& analysis, size_t offset) -> std::optional<OwnerWord>;
auto OwnerWordNote(const OwnerWord& word, const std::string& params) -> std::string;
auto UserAnnotationSite(const Analysis& analysis, size_t offset, bool fullSpan)
    -> std::optional<std::pair<Span, std::string>>
{
    if (!analysis.m_Program || analysis.m_Program->m_Units.empty())
    {
        return std::nullopt;
    }
    const auto k_Scan = [&](const std::vector<UserAnnotation>& list) -> std::optional<std::pair<Span, std::string>>
    {
        for (const auto& ua : list)
        {
            const Span k_Span = fullSpan ? ua.m_Span : ua.m_PathSpan;
            if (!ua.m_DisplayValue.empty() && k_Span.m_Start <= offset && offset < k_Span.m_End)
            {
                return std::pair{k_Span, ua.m_DisplayValue};
            }
        }
        return std::nullopt;
    };
    const auto& mod = analysis.m_Program->m_Units[0]->m_Module;
    for (const auto& s : mod.m_Structures)
    {
        if (auto v = k_Scan(s.m_UserAnnotations))
        {
            return v;
        }
        for (const auto& f : s.m_Fields)
        {
            if (auto v = k_Scan(f.m_UserAnnotations))
            {
                return v;
            }
        }
    }
    for (const auto& e : mod.m_Enumerations)
    {
        if (auto v = k_Scan(e.m_UserAnnotations))
        {
            return v;
        }
        for (const auto& var : e.m_Variants)
        {
            if (auto v = k_Scan(var.m_UserAnnotations))
            {
                return v;
            }
            for (const auto& f : var.m_Fields)
            {
                if (auto v = k_Scan(f.m_UserAnnotations))
                {
                    return v;
                }
            }
        }
    }
    for (const auto& fn : mod.m_Functions)
    {
        if (auto v = k_Scan(fn.m_UserAnnotations))
        {
            return v;
        }
    }
    return std::nullopt;
}
auto UserAnnotationValue(const Analysis& analysis, size_t offset) -> std::optional<std::string>
{
    if (auto hit = UserAnnotationSite(analysis, offset, false))
    {
        return std::move(hit->second);
    }
    return std::nullopt;
}
} // namespace
namespace
{
auto IsSynthesizedSelfDecl(const Analysis& analysis, const SymbolReference& reference) -> bool
{
    if (reference.m_Kind != SymbolReference::Kind::Local || !analysis.m_Program ||
        analysis.m_Program->m_Units.empty() || !analysis.m_Source)
    {
        return false;
    }
    if (!reference.m_Detail.starts_with("let self: ") && !reference.m_Detail.starts_with("var self: "))
    {
        return false;
    }
    const auto& text = analysis.m_Source->m_Text;
    if (reference.m_Span.m_Start > reference.m_Span.m_End || reference.m_Span.m_End > text.size() ||
        text.compare(reference.m_Span.m_Start, reference.m_Span.m_End - reference.m_Span.m_Start, "self") == 0)
    {
        return false;
    }
    for (const auto& fn : analysis.m_Program->m_Units[0]->m_Module.m_Functions)
    {
        if (HasSynthesizedSelfParam(fn) && fn.m_Parameters.front().m_Span.m_Start == reference.m_Span.m_Start &&
            fn.m_Parameters.front().m_Span.m_End == reference.m_Span.m_End)
        {
            return true;
        }
    }
    return false;
}
} // namespace
// The checker-recorded link under `offset` (the innermost; ties -> the first
// recorded), else a type path resolved by the checker.
auto Server::ResolveAt(Analysis& analysis, size_t offset) -> std::optional<SymbolReference>
{
    IndexPositions(analysis);
    const SymbolReference* best = nullptr;
    if (analysis.m_ReferenceSpans)
    {
        for (const auto k_I : analysis.m_ReferenceSpans->Containing(offset))
        {
            const auto& reference = analysis.m_Index.m_References[k_I];
            if (IsSynthesizedSelfDecl(analysis, reference))
            {
                continue;
            }
            if (!best || reference.m_Span.m_End - reference.m_Span.m_Start < best->m_Span.m_End - best->m_Span.m_Start)
            {
                best = &reference;
            }
        }
    }
    if (best)
    {
        return *best;
    }
    if (!analysis.m_Program || analysis.m_Program->m_Units.empty() || !analysis.m_TypePathSpans)
    {
        return {};
    }
    const auto& text = analysis.m_Source->m_Text;
    for (const auto k_Path : analysis.m_TypePathSpans->Containing(offset))
    {
        const auto& typePath = analysis.m_Layout.m_TypePaths[k_Path];
        const auto k_Segments = PathSpans(text, typePath.m_Start, typePath.m_End);
        std::string name;
        for (size_t i = 0; i < k_Segments.size(); ++i)
        {
            name += (i ? "." : "") + text.substr(k_Segments[i].m_Start, k_Segments[i].m_End - k_Segments[i].m_Start);
            if (offset < k_Segments[i].m_Start || offset > k_Segments[i].m_End)
            {
                continue;
            }
            std::optional<SymbolReference> found;
            const auto& unit = *analysis.m_Program->m_Units[0];
            if (i + 1 == k_Segments.size())
            {
                found = ResolveTypeReference(*analysis.m_Program, 0, name);
            }
            else if (const auto k_Module = unit.m_Imports.find(name); k_Module != unit.m_Imports.end())
            {
                found = DescribeModule(*analysis.m_Program->m_Units.at(k_Module->second));
            }
            if (found)
            {
                found->m_File = analysis.m_Source->m_Path;
                found->m_Span = k_Segments[i];
                return found;
            }
            break; // fall through to OwnerWord and Beta2026 `::` fallback
        }
    }
    const auto k_Word = FindOwnerWord(analysis, offset);
    if (!k_Word)
    {
        // Edition 3 (§2.3, §8.2): fallback lookup for `Type::member`,
        // `Type<T>::member`, `mod::Type::member`, `Self::member`,
        // `Enum::variant`, and `Type::ASSOC` paths when no direct
        // SymbolReference was recorded.
        if (analysis.m_LanguageMode == LanguageMode::Beta2026 && analysis.m_Program &&
            !analysis.m_Program->m_Units.empty())
        {
            const auto& tokens = analysis.m_Layout.m_Tokens;
            const auto k_Tok = std::partition_point(tokens.begin(), tokens.end(),
                                                    [&](const Token& token)
                                                    {
                                                        return token.m_Span.m_End < offset;
                                                    });
            if (k_Tok != tokens.end() && k_Tok->m_Span.m_Start <= offset && k_Tok->m_Kind == Token::Kind::Word &&
                k_Tok - tokens.begin() >= 2 && k_Tok[-1].m_Text == "::")
            {
                // Defer `type T[::I]::Name = ...;` declaration heads to FindConformanceSite.
                for (const auto& def : analysis.m_Program->m_Units[0]->m_Module.m_AssociatedDefinitions)
                {
                    const auto k_Eq = text.find('=', def.m_Span.m_Start);
                    const auto k_HeadEnd =
                        (k_Eq != std::string::npos && k_Eq < def.m_Span.m_End) ? k_Eq : def.m_Span.m_End;
                    if (def.m_Span.m_Start <= k_Tok->m_Span.m_Start && k_Tok->m_Span.m_End <= k_HeadEnd &&
                        k_Tok->m_Text == def.m_Name)
                    {
                        return {};
                    }
                }
                auto ownerTok = k_Tok - 2;
                // Skip `<...>` generic arguments before `::` (e.g. `Type<T>::m`).
                if (ownerTok->m_Kind == Token::Kind::Symbol &&
                    ownerTok->m_Text.find_first_not_of('>') == std::string::npos)
                {
                    int depth = 0;
                    bool matched = false;
                    for (auto t = ownerTok;; --t)
                    {
                        if (t->m_Kind == Token::Kind::Symbol)
                        {
                            if (t->m_Text == "<")
                            {
                                if (--depth == 0)
                                {
                                    if (t != tokens.begin())
                                    {
                                        ownerTok = t - 1;
                                        matched = true;
                                    }
                                    break;
                                }
                            }
                            else if (t->m_Text.find_first_not_of('>') == std::string::npos)
                            {
                                depth += static_cast<int>(t->m_Text.size());
                            }
                        }
                        if (t == tokens.begin() || t->m_Text == ";" || t->m_Text == "{")
                        {
                            break;
                        }
                    }
                    if (!matched)
                    {
                        ownerTok = tokens.end();
                    }
                }
                if (ownerTok != tokens.end() && ownerTok->m_Kind == Token::Kind::Word)
                {
                    const auto& rootUnit = *analysis.m_Program->m_Units[0];
                    const Unit* targetUnit = &rootUnit;
                    std::string ownerName = ownerTok->m_Text;
                    // Collect any leading module qualifier (`mod::Type::m`).
                    std::vector<std::string> quals;
                    auto q = ownerTok;
                    while (q - tokens.begin() >= 2 && q[-1].m_Text == "::" && q[-2].m_Kind == Token::Kind::Word)
                    {
                        quals.push_back(q[-2].m_Text);
                        q -= 2;
                    }
                    if (!quals.empty())
                    {
                        std::string modPath;
                        for (auto it = quals.rbegin(); it != quals.rend(); ++it)
                        {
                            if (!modPath.empty())
                            {
                                modPath += '.';
                            }
                            modPath += *it;
                        }
                        if (const auto* modUnit = ExactUnit(*analysis.m_Program, rootUnit, modPath))
                        {
                            targetUnit = modUnit;
                        }
                        else if (const auto k_Imp = rootUnit.m_Imports.find(modPath); k_Imp != rootUnit.m_Imports.end())
                        {
                            targetUnit = analysis.m_Program->m_Units.at(k_Imp->second).get();
                        }
                    }
                    else if (ownerName == "Self")
                    {
                        for (const auto& fn : rootUnit.m_Module.m_Functions)
                        {
                            if (!fn.m_Closure && fn.m_Span.m_Start <= offset && offset < fn.m_Span.m_End)
                            {
                                const auto k_Dot = fn.m_Name.rfind('.');
                                ownerName = !fn.m_DestructorTarget.empty() ? fn.m_DestructorTarget
                                            : k_Dot != std::string::npos   ? fn.m_Name.substr(0, k_Dot)
                                                                           : std::string();
                                break;
                            }
                        }
                    }
                    else if (const auto k_Sym = rootUnit.m_ImportedSymbols.find(ownerName);
                             k_Sym != rootUnit.m_ImportedSymbols.end())
                    {
                        targetUnit = analysis.m_Program->m_Units.at(k_Sym->second.m_Unit).get();
                        ownerName = k_Sym->second.m_Name;
                    }
                    // Follow type aliases (e.g. `type Twin<T> = Pair<T, T>;` in `Twin<u8>::make`).
                    for (int hop = 0; hop < 8 && !ownerName.empty(); ++hop)
                    {
                        const TypeAlias* matched = nullptr;
                        for (const auto& alias : targetUnit->m_Module.m_Aliases)
                        {
                            if (alias.m_Name == ownerName)
                            {
                                matched = &alias;
                                break;
                            }
                        }
                        if (!matched)
                        {
                            break;
                        }
                        const Type& target = matched->m_Resolved ? *matched->m_Resolved : matched->m_Target;
                        if (target.m_Form != Type::Form::Named)
                        {
                            break;
                        }
                        std::string next = target.m_Name.Str();
                        if (const auto k_Lt = next.find('<'); k_Lt != std::string::npos)
                        {
                            next.resize(k_Lt);
                        }
                        if (const auto k_Dot = next.rfind('.'); k_Dot != std::string::npos)
                        {
                            const std::string k_Mod = next.substr(0, k_Dot);
                            ownerName = next.substr(k_Dot + 1);
                            const Unit* nextUnit = ExactUnit(*analysis.m_Program, *targetUnit, k_Mod);
                            if (!nextUnit)
                            {
                                for (const auto& u : analysis.m_Program->m_Units)
                                {
                                    if (u && u->m_Module.m_Name == k_Mod)
                                    {
                                        nextUnit = u.get();
                                        break;
                                    }
                                }
                            }
                            if (nextUnit)
                            {
                                targetUnit = nextUnit;
                            }
                            else
                            {
                                ownerName.clear();
                                break;
                            }
                        }
                        else if (const auto k_Sym = targetUnit->m_ImportedSymbols.find(next);
                                 k_Sym != targetUnit->m_ImportedSymbols.end())
                        {
                            targetUnit = analysis.m_Program->m_Units.at(k_Sym->second.m_Unit).get();
                            ownerName = k_Sym->second.m_Name;
                        }
                        else
                        {
                            ownerName = std::move(next);
                        }
                    }
                    const auto& member = k_Tok->m_Text;
                    const auto& unit = *targetUnit;
                    const auto k_Target = [&]() -> std::optional<SymbolReference>
                    {
                        if (!ownerName.empty() && unit.m_Source)
                        {
                            const std::string k_Prefix = ownerName + '.';
                            for (const auto& fn : unit.m_Module.m_Functions)
                            {
                                if (fn.m_Name == k_Prefix + member)
                                {
                                    auto ref = Describe(unit, fn);
                                    ref.m_File = analysis.m_Source->m_Path;
                                    ref.m_Span = k_Tok->m_Span;
                                    return ref;
                                }
                            }
                            if (analysis.m_Program->m_Enumerations)
                            {
                                const std::string k_Key = unit.m_Module.m_Name + '.' + ownerName;
                                if (const auto k_Ef = analysis.m_Program->m_Enumerations->find(k_Key);
                                    k_Ef != analysis.m_Program->m_Enumerations->end())
                                {
                                    const auto& en = *k_Ef->second;
                                    for (size_t i = 0; i < en.m_Variants.size(); ++i)
                                    {
                                        if (en.m_Variants[i].m_Name == member)
                                        {
                                            auto ref = Describe(unit, en, i);
                                            ref.m_File = analysis.m_Source->m_Path;
                                            ref.m_Span = k_Tok->m_Span;
                                            return ref;
                                        }
                                    }
                                }
                            }
                            for (const auto& c : unit.m_Module.m_Constants)
                            {
                                if (c.m_Name == k_Prefix + member)
                                {
                                    auto ref = Describe(unit, c);
                                    ref.m_File = analysis.m_Source->m_Path;
                                    ref.m_Span = k_Tok->m_Span;
                                    return ref;
                                }
                            }
                            for (const auto& def : unit.m_Module.m_AssociatedDefinitions)
                            {
                                const auto& defOwner = def.m_Owner.m_Name.Str();
                                if ((defOwner == ownerName || defOwner.ends_with("." + ownerName)) &&
                                    def.m_Name == member)
                                {
                                    SymbolReference ref;
                                    ref.m_Kind = SymbolReference::Kind::Alias;
                                    ref.m_File = analysis.m_Source->m_Path;
                                    ref.m_Span = k_Tok->m_Span;
                                    ref.m_Target = unit.m_Source->m_Path;
                                    ref.m_Declaration = def.m_Span;
                                    const auto k_Res = def.m_Resolved ? def.m_Resolved : def.m_Type;
                                    ref.m_Detail = "type ";
                                    ref.m_Detail += ownerName;
                                    ref.m_Detail += "::";
                                    ref.m_Detail += member;
                                    ref.m_Detail += " = ";
                                    ref.m_Detail += DisplayType(*k_Res);
                                    return ref;
                                }
                            }
                        }
                        return std::nullopt;
                    }();
                    if (k_Target)
                    {
                        return k_Target;
                    }
                }
            }
            // Handle `Type[<Args>]::member` (with optional `mod::` prefix) when hovering `Type`.
            if (k_Tok != tokens.end() && k_Tok->m_Span.m_Start <= offset && k_Tok->m_Kind == Token::Kind::Word &&
                k_Tok->m_Text != "Self" && k_Tok + 1 != tokens.end())
            {
                auto after = k_Tok + 1;
                if (after->m_Text == "<")
                {
                    int depth = 0;
                    bool matched = false;
                    for (; after != tokens.end() && after->m_Kind != Token::Kind::End; ++after)
                    {
                        if (after->m_Kind == Token::Kind::Symbol)
                        {
                            if (after->m_Text == "<")
                            {
                                ++depth;
                            }
                            else if (after->m_Text.find_first_not_of('>') == std::string::npos)
                            {
                                depth -= static_cast<int>(after->m_Text.size());
                                if (depth <= 0)
                                {
                                    ++after;
                                    matched = depth == 0;
                                    break;
                                }
                            }
                            else if (after->m_Text == ";" || after->m_Text == "{" || after->m_Text == "(")
                            {
                                break;
                            }
                        }
                    }
                    if (!matched)
                    {
                        after = tokens.end();
                    }
                }
                if (after != tokens.end() && after->m_Text == "::" && after + 1 != tokens.end() &&
                    after[1].m_Kind == Token::Kind::Word)
                {
                    std::string fullName = k_Tok->m_Text;
                    std::string prefix;
                    auto q = k_Tok;
                    while (q - tokens.begin() >= 2 && q[-1].m_Text == "::" && q[-2].m_Kind == Token::Kind::Word)
                    {
                        if (prefix.empty())
                        {
                            prefix = q[-2].m_Text;
                        }
                        else
                        {
                            prefix.insert(0, 1, '.');
                            prefix.insert(0, q[-2].m_Text);
                        }
                        q -= 2;
                    }
                    if (!prefix.empty())
                    {
                        fullName = prefix + "." + fullName;
                    }
                    if (auto typeRef = ResolveTypeReference(*analysis.m_Program, 0, fullName))
                    {
                        typeRef->m_File = analysis.m_Source->m_Path;
                        typeRef->m_Span = k_Tok->m_Span;
                        return typeRef;
                    }
                }
            }
            // Implicit `self` inside a Beta2026 method body (`HasSynthesizedSelfParam`).
            if (k_Tok != tokens.end() && k_Tok->m_Span.m_Start <= offset && k_Tok->m_Kind == Token::Kind::Word &&
                k_Tok->m_Text == "self" &&
                (k_Tok == tokens.begin() || (k_Tok[-1].m_Text != "." && k_Tok[-1].m_Text != "::")))
            {
                const Function* enclosing = nullptr;
                for (const auto& fn : analysis.m_Program->m_Units[0]->m_Module.m_Functions)
                {
                    if (!HasSynthesizedSelfParam(fn) || !fn.m_Body)
                    {
                        continue;
                    }
                    if (fn.m_Body->m_Span.m_Start <= offset && offset < fn.m_Body->m_Span.m_End)
                    {
                        if (!enclosing || (fn.m_Body->m_Span.m_End - fn.m_Body->m_Span.m_Start) <
                                              (enclosing->m_Body->m_Span.m_End - enclosing->m_Body->m_Span.m_Start))
                        {
                            enclosing = &fn;
                        }
                    }
                }
                if (enclosing)
                {
                    const auto& param = enclosing->m_Parameters.front();
                    SymbolReference ref;
                    ref.m_Kind = SymbolReference::Kind::Local;
                    ref.m_File = analysis.m_Source->m_Path;
                    ref.m_Span = k_Tok->m_Span;
                    ref.m_Target = analysis.m_Source->m_Path;
                    ref.m_Declaration = param.m_Span;
                    ref.m_Detail =
                        std::string(param.m_MutableBinding ? "var " : "let ") + "self: " + DisplayType(param.m_Type);
                    return ref;
                }
            }
        }
        return {};
    }
    auto found = ResolveTypeReference(*analysis.m_Program, 0, k_Word->m_Owner);
    if (found)
    {
        found->m_File = analysis.m_Source->m_Path;
        found->m_Span = k_Word->m_Span;
    }
    return found;
}
namespace
{
// c-raw-mem-ed4: `Self` inside a method (D482) and the target of `drop fn
// Holder(..)` (D480) name the owning struct / enum; the checker records no link
// for either spelling.
auto FindOwnerWord(const Analysis& analysis, size_t offset) -> std::optional<OwnerWord>
{
    if (!analysis.m_Program || analysis.m_Program->m_Units.empty())
    {
        return std::nullopt;
    }
    const auto& tokens = analysis.m_Layout.m_Tokens;
    const auto k_At = std::partition_point(tokens.begin(), tokens.end(),
                                           [&](const Token& token)
                                           {
                                               return token.m_Span.m_End < offset;
                                           });
    if (k_At == tokens.end() || k_At->m_Span.m_Start > offset || k_At->m_Kind != Token::Kind::Word)
    {
        return std::nullopt;
    }
    OwnerWord word{k_At->m_Span, "", k_At->m_Text == "Self"};
    if (word.m_Self)
    {
        for (const auto& function : analysis.m_Program->m_Units[0]->m_Module.m_Functions)
        {
            if (!function.m_Closure && function.m_Span.m_Start <= offset && offset < function.m_Span.m_End)
            {
                const auto k_Dot = function.m_Name.find('.');
                word.m_Owner = !function.m_DestructorTarget.empty() ? function.m_DestructorTarget
                               : k_Dot != std::string::npos         ? function.m_Name.substr(0, k_Dot)
                                                                    : std::string();
                break;
            }
        }
    }
    else if (k_At - tokens.begin() >= 2 && k_At[-1].m_Text == "fn" && k_At[-2].m_Text == "drop")
    {
        word.m_Owner = k_At->m_Text;
    }
    if (word.m_Owner.empty())
    {
        return std::nullopt;
    }
    return word;
}
// The note for an OwnerWord hover: what `Self` stands for / that the destructor
// runs per instance of a generic struct. `params` = the owner's written `<A,
// B>` (empty: not generic).
auto OwnerWordNote(const OwnerWord& word, const std::string& params) -> std::string
{
    const auto k_Shown = "`" + word.m_Owner + params + "`";
    if (word.m_Self)
    {
        return "`Self` here is " + k_Shown + (params.empty() ? "." : " (the parametric instance of this method).");
    }
    return params.empty() ? "Destructor of " + k_Shown + "."
                          : "Destructor of generic " + k_Shown + ": runs per instance (each concrete `" + word.m_Owner +
                                "<..>` drops through its own copy).";
}
} // namespace
// D262 / R2 / layout site hovers live in NavigationSites.cpp.
auto Server::Hover(Document& document, const Json& params) -> Json
{
    if (auto ui = ProjectRequest(document, params, NavigationKind::Hover))
    {
        return std::move(*ui);
    }
    auto* analysis = Current(document);
    if (!analysis)
    {
        return {};
    }
    const LineIndex k_Lines(analysis->m_Source->m_Text);
    const auto k_Offset = k_Lines.Offset(params.Get("position"), m_Utf8);
    if (!k_Offset)
    {
        return {};
    }
    auto found = ResolveAt(*analysis, *k_Offset);
    const auto k_Explained = DiagnosticHover(*analysis, *k_Offset); // D264
    if (!found)
    {
        // No symbol here: a diagnostic's explain text (D264), else the systems
        // notes (D262): the heap size a `new` allocates, or an item compiled out
        // for the target.
        Span at;
        std::string note;
        if (const auto k_Conformed = FindConformanceSite(*analysis, *k_Offset); k_Conformed)
        {
            // IS1 C3: list item / statement interface, `type T.Name`, requirement
            // name.
            at = k_Conformed->m_At;
            note = k_Conformed->m_Note + (k_Explained ? "\n\n---\n\n" + k_Explained->second : "");
        }
        else if (const auto k_Generic = GenericSite(*analysis, *k_Offset); k_Generic)
        {
            // The parameter first; the E0901 explain text (first parameter) after it.
            at = k_Generic->first;
            note = k_Generic->second + (k_Explained ? "\n\n---\n\n" + k_Explained->second : "");
        }
        else if (const auto k_Flagged = k_Explained ? BuiltinSite(*analysis, *k_Offset) : std::nullopt; k_Flagged)
        {
            // A builtin under a diagnostic (e.g. `i32` in a runtime `$"` hole,
            // E0901): its doc first, the explain text after it (like a generic
            // parameter).
            at = k_Flagged->first;
            note = k_Flagged->second + "\n\n---\n\n" + k_Explained->second;
        }
        else if (k_Explained)
        {
            at = k_Explained->first;
            note = k_Explained->second;
        }
        else if (const auto k_Layout = LayoutSite(*analysis, *k_Offset); k_Layout)
        {
            at = k_Layout->first;
            note = k_Layout->second;
        }
        else if (const auto k_Site = NewSite(*analysis, *k_Offset); k_Site)
        {
            at = k_Site->first;
            note = k_Site->second;
        }
        else if (const auto k_Builtin = BuiltinSite(*analysis, *k_Offset); k_Builtin)
        {
            at = k_Builtin->first;
            note = k_Builtin->second;
        }
        else if (const auto k_Literal = LiteralSite(*analysis, *k_Offset); k_Literal)
        {
            at = k_Literal->first;
            note = k_Literal->second;
        }
        else if (const auto k_Ua = UserAnnotationSite(*analysis, *k_Offset, true); k_Ua)
        {
            at = k_Ua->first;
            note = "Evaluated annotation: `" + k_Ua->second + "`" +
                   (k_Explained ? "\n\n---\n\n" + k_Explained->second : "");
        }
        else
        {
            for (const auto& span : analysis->m_Inactive)
            {
                if (span.m_Start <= *k_Offset && *k_Offset < span.m_End)
                {
                    at = span;
                    note = "Inactive: compiled out for target '" + analysis->m_Target + "'.";
                    break;
                }
            }
        }
        if (note.empty())
        {
            return {};
        }
        return Json::Object()
            .Set("contents", Json::Object().Set("kind", Json::String("markdown")).Set("value", Json::String(note)))
            .Set("range", k_Lines.Range(at, m_Utf8));
    }
    // A method of a generic struct at a call site: the instance's signature
    // (c-generic-methods).
    const auto k_InstanceCall = MethodInstanceNote(*analysis, *found,
                                                   [&](size_t at)
                                                   {
                                                       return ResolveAt(*analysis, at);
                                                   });
    auto detail = std::move(found->m_Detail);
    // `///` lines above the declaration (D234), after the code block; not for a
    // local.
    std::string documentation;
    if (found->m_Kind != SymbolReference::Kind::Local && found->m_Declaration.m_End > found->m_Declaration.m_Start)
    {
        if (const auto* owner = UnitText(*analysis, found->m_Target))
        {
            Docs docs;
            documentation = docs(*owner, found->m_Declaration);
        }
    }
    // D7.4 (L7.6): ownership metadata (receiver view, borrow origin, Caps +
    // failing path, closure captures, live-across-await, allocation marker) sits
    // after systems layout/value and before doc comments.
    const auto k_Systems = SystemsBlock(*analysis, *found);
    if (const auto k_Ownership = OwnershipHoverNotes(*analysis, *found, k_Systems); !k_Ownership.empty())
    {
        documentation = k_Ownership + (documentation.empty() ? "" : "\n\n" + documentation);
    }
    // Systems block (D262): layout / constant value / `@target` state, between
    // code and docs.
    if (!k_Systems.empty())
    {
        documentation = k_Systems + (documentation.empty() ? "" : "\n\n" + documentation);
    }
    if (const auto k_Evaluated = UserAnnotationValue(*analysis, *k_Offset))
    {
        const std::string k_Line = "Evaluated annotation: `" + *k_Evaluated + "`";
        documentation = k_Line + (documentation.empty() ? "" : "\n\n" + documentation);
    }
    // `Pair<u8, u64>` (c5): the instance's text in the code block, its layout
    // first.
    if (const auto k_Instance = DescribeInstance(*analysis, *k_Offset, *found))
    {
        const auto k_Name = k_Instance->m_Text.substr(0, k_Instance->m_Text.find('<'));
        if (detail.ends_with(k_Name))
        {
            detail += k_Instance->m_Text.substr(k_Name.size());
        }
        if (!k_Instance->m_Facts.empty())
        {
            documentation = k_Instance->m_Facts + (documentation.empty() ? "" : "\n\n" + documentation);
        }
    }
    // c-raw-mem-ed4: `Self` (D482) / `drop fn Holder` (D480): what the owner word
    // stands for.
    if (const auto k_Word = FindOwnerWord(*analysis, *k_Offset);
        k_Word && found->m_Span.m_Start == k_Word->m_Span.m_Start &&
        (found->m_Kind == SymbolReference::Kind::Structure || found->m_Kind == SymbolReference::Kind::Enumeration))
    {
        std::string ownerParams;
        const auto& text = analysis->m_Source->m_Text;
        if (found->m_Target == analysis->m_Source->m_Path && found->m_Declaration.m_End < text.size() &&
            text[found->m_Declaration.m_End] == '<')
        {
            // The `>` matching the list's `<`: a nested bound (`<T: Show<u8>>`) keeps
            // its own `>` (c-debt-batch2). Parser tokens (c-debt-batch3): comments
            // are no tokens; a declaration list keeps a nested `>>` joined, so each
            // leading `>` closes one level.
            auto close = std::string::npos;
            const auto k_Limit = std::min(text.size(), found->m_Declaration.m_End + 201);
            const auto& lexed = analysis->m_Layout.m_Tokens;
            size_t depth = 0;
            for (auto t = std::partition_point(lexed.begin(), lexed.end(),
                                               [&](const Agni::Token& token)
                                               {
                                                   return token.m_Span.m_Start < found->m_Declaration.m_End;
                                               });
                 t != lexed.end() && t->m_Span.m_Start < k_Limit && close == std::string::npos; ++t)
            {
                if (t->m_Kind != Agni::Token::Kind::Symbol)
                {
                    continue;
                }
                if (t->m_Text == "<")
                {
                    ++depth;
                }
                // `>=` / `>>=` in a default (`<N: usize = A >= B>`) compare, never
                // close.
                if (t->m_Text.find_first_not_of('>') != std::string::npos)
                {
                    continue;
                }
                for (size_t i = 0; i < t->m_Text.size() && t->m_Text[i] == '>' && depth > 0; ++i)
                {
                    if (--depth == 0)
                    {
                        close = t->m_Span.m_Start + i;
                        break;
                    }
                }
            }
            if (close != std::string::npos)
            {
                ownerParams = text.substr(found->m_Declaration.m_End, close + 1 - found->m_Declaration.m_End);
            }
        }
        const auto k_Note = OwnerWordNote(*k_Word, ownerParams);
        documentation = k_Note + (documentation.empty() ? "" : "\n\n" + documentation);
    }
    // IS1 C3: `fn T.m` meeting a requirement says which (`satisfies
    // Drawable.draw`). L5.4: derived contract card (`alloc`, `panics`, `blocks`,
    // `thread`) for hovered functions.
    if (analysis->m_Program &&
        (found->m_Kind == SymbolReference::Kind::Method || found->m_Kind == SymbolReference::Kind::Function))
    {
        const auto k_ReplaceSignature = [&](const std::string& sig)
        {
            if (detail.starts_with("module "))
            {
                const auto k_Nl = detail.find('\n');
                if (k_Nl != std::string::npos)
                {
                    detail = detail.substr(0, k_Nl + 1) + sig;
                    return;
                }
            }
            detail = sig;
        };
        if (const auto k_Delegated = FindDelegatedForwarder(*analysis->m_Program, *found))
        {
            const std::string_view k_DelText = k_Delegated->m_Unit && k_Delegated->m_Unit->m_Source
                                                   ? std::string_view(k_Delegated->m_Unit->m_Source->m_Text)
                                                   : std::string_view{};
            k_ReplaceSignature(DisplayFunction(*k_Delegated->m_Method, k_DelText));
            std::string prov = "delegated via field '" + k_Delegated->m_FieldName + "'";
            if (!k_Delegated->m_InterfaceName.empty())
            {
                prov += " (" + k_Delegated->m_InterfaceName + ")";
            }
            documentation = prov + (documentation.empty() ? "" : "\n\n" + documentation);
        }
        std::string met;
        std::string viewNote;
        std::optional<Doc::ContractCard> hoveredContract;
        for (const auto& unit : analysis->m_Program->m_Units)
        {
            if (unit->m_Source->m_Path != found->m_Target)
            {
                continue;
            }
            for (const auto& function : unit->m_Module.m_Functions)
            {
                const auto k_At = Describe(*unit, function).m_Declaration;
                if (k_At.m_Start != found->m_Declaration.m_Start || k_At.m_End != found->m_Declaration.m_End)
                {
                    continue;
                }
                if (unit->m_Module.m_LanguageMode == LanguageMode::Beta2026 ||
                    function.m_WrittenReceiverMode != Function::WrittenReceiverMode::None ||
                    function.m_AssociatedSyntax || HasParameterDefaults(function))
                {
                    const std::string_view k_UnitText =
                        unit->m_Source ? std::string_view(unit->m_Source->m_Text) : std::string_view{};
                    k_ReplaceSignature(DisplayFunction(function, k_UnitText));
                }
                if (viewNote.empty())
                {
                    viewNote = FormatReceiverViewNote(function);
                }
                if (!hoveredContract && function.m_PublicSymbol)
                {
                    hoveredContract = Doc::DeriveContract(*analysis->m_Program, *unit, function);
                }
                for (const auto& text : SatisfiedRequirements(*analysis->m_Program, *unit, function))
                {
                    met += (met.empty() ? "" : ", ") + ("`" + text + "`");
                }
            }
            if (!hoveredContract)
            {
                for (const auto& iface : unit->m_Module.m_Interfaces)
                {
                    for (const auto& req : iface.m_Requirements)
                    {
                        const auto k_At = Describe(*unit, req).m_Declaration;
                        if (k_At.m_Start == found->m_Declaration.m_Start && k_At.m_End == found->m_Declaration.m_End)
                        {
                            if (unit->m_Module.m_LanguageMode == LanguageMode::Beta2026 ||
                                req.m_WrittenReceiverMode != Function::WrittenReceiverMode::None ||
                                req.m_AssociatedSyntax || HasParameterDefaults(req))
                            {
                                const std::string_view k_UnitText =
                                    unit->m_Source ? std::string_view(unit->m_Source->m_Text) : std::string_view{};
                                k_ReplaceSignature(FormatRequirementSignature(req, k_UnitText));
                            }
                            if (viewNote.empty())
                            {
                                viewNote = FormatReceiverViewNote(req);
                            }
                            if (!iface.m_PublicSymbol)
                            {
                                break;
                            }
                            auto card = Doc::DeriveSignatureContract(*analysis->m_Program, req);
                            if (iface.m_Name == "Allocator")
                            {
                                card.m_Alloc = Doc::ContractLevel::May;
                            }
                            else if (iface.m_Name == "Read" || iface.m_Name == "Write" || iface.m_Name == "Flush" ||
                                     iface.m_Name == "Seek")
                            {
                                card.m_Blocks = Doc::ContractLevel::May;
                                card.m_Panics = Doc::ContractLevel::May;
                            }
                            else if (iface.m_Name != "Eq" && iface.m_Name != "Order" && iface.m_Name != "Hash" &&
                                     iface.m_Name != "Describe" && iface.m_Name != "Copy" &&
                                     iface.m_Name != "Operation")
                            {
                                card.m_Panics = Doc::ContractLevel::May;
                            }
                            hoveredContract = card;
                            break;
                        }
                    }
                    if (hoveredContract)
                    {
                        break;
                    }
                }
            }
        }
        if (!viewNote.empty())
        {
            documentation = viewNote + (documentation.empty() ? "" : "\n\n" + documentation);
        }
        if (hoveredContract)
        {
            const std::string k_Line = "Contract: " + Doc::ContractSummaryText(*hoveredContract);
            documentation = k_Line + (documentation.empty() ? "" : "\n\n" + documentation);
        }
        if (!met.empty())
        {
            documentation = "Satisfies " + met + "." + (documentation.empty() ? "" : "\n\n" + documentation);
        }
    }
    // R6a.9e slice 2 (D790): an item of a `[c-import.*]` synthetic package (id
    // `c_import_<root>`) says it is a C binding and from which header (bind-c's
    // banner line names it).
    if (analysis->m_Program)
    {
        for (const auto& unit : analysis->m_Program->m_Units)
        {
            if (unit->m_Source->m_Path != found->m_Target || !unit->m_PackageId.starts_with("c_import_"))
            {
                continue;
            }
            const auto& text = unit->m_Source->m_Text;
            const auto k_Cli = k_ToolName;
            std::string marker = "C import (" + std::string(k_Cli) + " bind-c).";
            constexpr auto k_Prefix = BindC::k_BannerAgni;
            const auto k_Start = k_Prefix.size() + BindC::k_BannerFrom.size();
            if (text.starts_with(k_Prefix) &&
                text.compare(k_Prefix.size(), BindC::k_BannerFrom.size(), BindC::k_BannerFrom) == 0)
            {
                const auto k_End = text.find(BindC::k_BannerEnd, k_Start);
                if (k_End != std::string::npos && k_End - k_Start <= 256)
                {
                    marker = "C import from `" + text.substr(k_Start, k_End - k_Start) + "` (" + std::string(k_Cli) +
                             " bind-c).";
                }
            }
            if (!documentation.empty())
            {
                marker += "\n\n";
                marker += documentation;
            }
            documentation = std::move(marker);
            break;
        }
    }
    if (k_InstanceCall)
    {
        documentation = *k_InstanceCall + (documentation.empty() ? "" : "\n\n" + documentation);
    }
    if (!found->m_DerefNote.empty())
    {
        documentation = found->m_DerefNote + (documentation.empty() ? "" : "\n\n" + documentation);
    }
    // The 64 KiB response cap covers the documentation too, so the code block
    // gives way.
    if (k_Explained)
    { // the error under the name: explain text after the symbol's
      // own docs
        documentation += (documentation.empty() ? "" : "\n\n") + std::string("---\n\n") + k_Explained->second;
    }
    const auto k_Budget = k_MaxHoverBytes - std::min(documentation.size(), k_MaxHoverBytes);
    if (detail.size() > k_Budget)
    {
        // Response cap: cut on a UTF-8 boundary and say so inside the block.
        size_t cut = k_Budget;
        while (cut > 0 && (static_cast<unsigned char>(detail[cut]) & 0xc0u) == 0x80u)
        {
            --cut;
        }
        detail.resize(cut);
        detail += "\n// ... hover truncated at " + std::to_string(k_MaxHoverBytes) + " bytes";
    }
    return Json::Object()
        .Set("contents", Json::Object()
                             .Set("kind", Json::String("markdown"))
                             .Set("value", Json::String("```agni\n" + detail + "\n```" +
                                                        (documentation.empty() ? "" : "\n\n" + documentation))))
        .Set("range", k_Lines.Range(found->m_Span, m_Utf8));
}
auto Server::Definition(Document& document, const Json& params) -> Json
{
    if (auto ui = ProjectRequest(document, params, NavigationKind::Definition))
    {
        return std::move(*ui);
    }
    auto* analysis = Current(document);
    if (!analysis)
    {
        return {};
    }
    const LineIndex k_Lines(analysis->m_Source->m_Text);
    const auto k_Offset = k_Lines.Offset(params.Get("position"), m_Utf8);
    if (!k_Offset)
    {
        return {};
    }
    auto found = ResolveAt(*analysis, *k_Offset);
    if (!found)
    {
        // IS1 C3: a list item / statement interface -> the interface; `type T.Name`
        // -> the interface's `type Name;`; a requirement name -> itself + every
        // method meeting it.
        if (const auto k_Conformed = FindConformanceSite(*analysis, *k_Offset))
        {
            if (k_Conformed->m_Targets.empty())
            {
                return {};
            }
            if (k_Conformed->m_Targets.size() == 1)
            {
                return LocationJson(*analysis, k_Conformed->m_Targets.front());
            }
            auto all = Json::Array();
            for (const auto& where : k_Conformed->m_Targets)
            {
                all.Push(LocationJson(*analysis, where));
            }
            return all;
        }
        // A generic parameter use (fn / struct / enum / alias; `T` of `T.Name` too)
        // -> its declaration in this file (c-fmt-generics2); `Name` of `T.Name` ->
        // the bound interface's `type Name;` (c-generic-methods).
        if (const auto k_Hit = GenericAt(*analysis, *k_Offset))
        {
            Location where;
            where.m_File = analysis->m_Source->m_Path;
            where.m_Bytes = k_Hit->m_Site.m_Param->m_Span;
            if (k_Hit->m_Projection)
            {
                if (!analysis->m_Program)
                {
                    return {};
                }
                const auto& text = analysis->m_Source->m_Text;
                const auto k_Name = std::string_view(text).substr(
                    k_Hit->m_Projection->m_Start, k_Hit->m_Projection->m_End - k_Hit->m_Projection->m_Start);
                const auto k_Bound =
                    BoundDeclaring(*analysis->m_Program, *k_Hit->m_Unit, *k_Hit->m_Site.m_Param, k_Name);
                if (!k_Bound.m_Type)
                {
                    return {};
                }
                where.m_File = k_Bound.m_File;
                where.m_Bytes = k_Bound.m_Type->m_Span;
            }
            return LocationJson(*analysis, where);
        }
        return {};
    }
    if (analysis->m_Program)
    {
        if (const auto k_Delegated = FindDelegatedForwarder(*analysis->m_Program, *found))
        {
            std::vector<Location> targets;
            if (k_Delegated->m_TargetImpl)
            {
                targets.push_back(*k_Delegated->m_TargetImpl);
            }
            if (k_Delegated->m_ConformanceSpan.m_End > k_Delegated->m_ConformanceSpan.m_Start && k_Delegated->m_Unit)
            {
                Location conf;
                conf.m_File = k_Delegated->m_Unit->m_Source->m_Path;
                conf.m_Bytes = k_Delegated->m_ConformanceSpan;
                targets.push_back(std::move(conf));
            }
            if (targets.size() == 1)
            {
                return LocationJson(*analysis, targets.front());
            }
            if (!targets.empty())
            {
                auto all = Json::Array();
                for (const auto& t : targets)
                {
                    all.Push(LocationJson(*analysis, t));
                }
                return all;
            }
        }
    }
    if (found->m_Target.empty())
    {
        return {};
    }
    Location where;
    where.m_File = found->m_Target;
    where.m_Bytes = found->m_Declaration;
    // A bound call (`x.m()` on `T: I`) links to I's requirement `fn m`; every
    // conformance method `X.m` follows it, so the editor offers those methods too
    // (D-C98).
    const auto k_Impls = InterfaceImplMethods(analysis->m_Program, *found);
    if (k_Impls.empty())
    {
        return LocationJson(*analysis, where);
    }
    auto all = Json::Array().Push(LocationJson(*analysis, where));
    for (const auto& impl : k_Impls)
    {
        all.Push(LocationJson(*analysis, impl));
    }
    return all;
}
namespace
{
auto TypeWordChar(char c) -> bool
{
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == ':';
}
// The spelled type of a hover detail: `let x: T`, `Struct.field: T`, `const N:
// T`, or the result of `fn f(...): T`; empty when there is none (a void
// function, a name that is no value).
auto DetailType(const SymbolReference& found) -> std::string
{
    auto line = found.m_Detail.substr(found.m_Detail.rfind('\n') + 1);
    switch (found.m_Kind)
    {
    case SymbolReference::Kind::Local:
    case SymbolReference::Kind::Field:
    case SymbolReference::Kind::Constant:
    {
        const auto k_Colon = line.find(": ");
        return k_Colon == std::string::npos ? std::string() : line.substr(k_Colon + 2);
    }
    case SymbolReference::Kind::Function:
    case SymbolReference::Kind::Method:
    {
        const auto k_Open = line.find('(');
        if (k_Open == std::string::npos)
        {
            return {};
        }
        size_t depth = 0;
        size_t at = k_Open;
        for (; at < line.size(); ++at)
        {
            depth += line[at] == '(';
            depth -= line[at] == ')';
            if (depth == 0)
            {
                break;
            }
        }
        const auto k_Rest = line.substr(std::min(at + 1, line.size()));
        return k_Rest.starts_with(": ") ? k_Rest.substr(2) : std::string();
    }
    case SymbolReference::Kind::Structure:
    case SymbolReference::Kind::Enumeration:
    case SymbolReference::Kind::Variant:
    case SymbolReference::Kind::Module:
    case SymbolReference::Kind::Alias:
    default:
        return {};
    }
}
} // namespace
// D278: the declaration of the structure / enumeration a value's type names
// (the first one inside a reference, owner, optional or `Result`); a type name
// itself goes to its own declaration.
auto Server::TypeDefinition(Document& document, const Json& params) -> Json
{
    auto* analysis = Current(document);
    if (!analysis || !analysis->m_Program)
    {
        return {};
    }
    const LineIndex k_Lines(analysis->m_Source->m_Text);
    const auto k_Offset = k_Lines.Offset(params.Get("position"), m_Utf8);
    if (!k_Offset)
    {
        return {};
    }
    auto found = ResolveAt(*analysis, *k_Offset);
    if (!found)
    {
        return {};
    }
    Location where;
    if (found->m_Kind == SymbolReference::Kind::Structure || found->m_Kind == SymbolReference::Kind::Enumeration ||
        found->m_Kind == SymbolReference::Kind::Alias)
    {
        where.m_File = found->m_Target;
        where.m_Bytes = found->m_Declaration;
        return found->m_Target.empty() ? Json() : LocationJson(*analysis, where);
    }
    const auto k_Type = DetailType(*found);
    auto& program = *analysis->m_Program;
    if (k_Type.empty() || !program.m_Structures || !program.m_Enumerations)
    {
        return {};
    }
    for (size_t at = 0; at < k_Type.size();)
    {
        if (!TypeWordChar(k_Type[at]))
        {
            ++at;
            continue;
        }
        auto end = at;
        while (end < k_Type.size() && TypeWordChar(k_Type[end]))
        {
            ++end;
        }
        const auto k_Word = k_Type.substr(at, end - at);
        at = end;
        std::string module;
        std::string name;
        for (const auto& [k_Key, k_Structure] : *program.m_Structures)
        {
            if (k_Structure->m_Tuple)
            {
                continue;
            }
            if (DisplayName(k_Key) == k_Word)
            {
                module = k_Structure->m_ModuleName;
                name = k_Key.substr(module.size() + 1);
            }
        }
        for (const auto& [k_Key, k_Enumeration] : *program.m_Enumerations)
        {
            if (module.empty() && DisplayName(k_Key) == k_Word)
            {
                module = k_Enumeration->m_ModuleName;
                name = k_Key.substr(module.size() + 1);
            }
        }
        if (module.empty())
        {
            continue;
        }
        for (size_t unit = 0; unit < program.m_Units.size(); ++unit)
        {
            if (program.m_Units[unit]->m_Module.m_Name != module)
            {
                continue;
            }
            if (const auto k_TypeReference = ResolveTypeReference(program, unit, name);
                k_TypeReference && !k_TypeReference->m_Target.empty())
            {
                where.m_File = k_TypeReference->m_Target;
                where.m_Bytes = k_TypeReference->m_Declaration;
                return LocationJson(*analysis, where);
            }
        }
    }
    return {};
}
} // namespace Agni::Lsp
