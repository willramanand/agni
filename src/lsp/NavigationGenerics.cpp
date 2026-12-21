#include "lsp/NavigationGenerics.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "lsp/NavigationConformance.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Server.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "source/Span.hpp"
#include "syntax/Token.hpp"

namespace Agni::Lsp
{
namespace
{

// End of the declaration whose generic parameters start at `from`: the `}`
// closing its first
// `{` (struct / enum, `braced`) or its first `;` outside brackets (alias). 0 =
// not found (recovered source): the parameters then stay unchecked for hover /
// tokens.
auto DeclarationEnd(const std::vector<Token>& tokens, size_t from, bool braced) -> size_t
{
    auto at = std::lower_bound(tokens.begin(), tokens.end(), from,
                               [](const Token& t, size_t offset)
                               {
                                   return t.m_Span.m_Start < offset;
                               });
    int depth = 0;
    for (; at != tokens.end() && at->m_Kind != Token::Kind::End; ++at)
    {
        if (at->m_Kind != Token::Kind::Symbol)
        {
            continue;
        }
        const auto& s = at->m_Text;
        if (s == "{" || s == "(" || s == "[")
        {
            ++depth;
        }
        else if (s == "}" || s == ")" || s == "]")
        {
            if (--depth <= 0 && braced && s == "}")
            {
                return at->m_Span.m_End;
            }
        }
        else if (!braced && s == ";" && depth == 0)
        {
            return at->m_Span.m_End;
        }
    }
    return 0;
}

// `T.Name` hover (c-fmt-generics2): the projection, the bound interface
// declaring `Name` and, per conformance to it in this module, the type the
// checker resolved `Name` to. A name no bound declares (a typo `T.Itme`, a
// method) says so instead (c-generic-methods).
auto ProjectionHover(const Program& program, const Unit& declaring, const GenericParam& param, std::string_view owner,
                     const std::string& name) -> std::string
{
    const std::string_view k_Sep = declaring.m_Module.m_LanguageMode == LanguageMode::Beta2026 ? "::" : ".";
    const std::string k_Code = "```agni\n" + param.m_Name + std::string(k_Sep) + name + "\n```\n\n";
    const auto k_Bound = BoundDeclaring(program, declaring, param, name).m_Interface;
    if (!k_Bound)
    {
        return k_Code + "Unknown associated type `" + name + "`: no bound of type parameter `" + param.m_Name +
               "` of `" + std::string(owner) + "` declares it" + (param.m_Bounds.empty() ? " (no bound)." : ".");
    }
    const std::string k_Text = k_Code + "Associated type `" + name + "` of type parameter `" + param.m_Name + "` of `" +
                               std::string(owner) + "`, declared by bound `" + k_Bound->m_Name + "`.";
    std::string instances;
    for (const auto& unit : program.m_Units)
    {
        for (const auto& record : unit->m_Module.m_StatementRecords)
        {
            // Same interface, not just the same last name (c-static-assert-ed review
            // nit).
            if (InterfaceNamed(program, *unit, record.m_InterfaceType.m_Name).first != k_Bound)
            {
                continue;
            }
            for (const auto& type : record.m_Types)
            {
                const auto& resolved = type.m_Resolved ? type.m_Resolved : type.m_Type;
                if (type.m_Name == name && resolved)
                {
                    instances += "\n- `" + DisplayType(record.m_Target) + "`: `" + DisplayType(*resolved) + "`";
                }
            }
        }
    }
    // IS1 C3: list conformances' `type T.Name = X;` (statement ones are
    // conformance types above).
    for (const auto& unit : program.m_Units)
    {
        for (const auto& definition : unit->m_Module.m_AssociatedDefinitions)
        {
            if (definition.m_Statement || definition.m_Name != name ||
                AssociatedInterface(program, *unit, definition) != k_Bound)
            {
                continue;
            }
            const auto& resolved = definition.m_Resolved ? definition.m_Resolved : definition.m_Type;
            instances += "\n- `" + DisplayType(definition.m_Owner) + "`: `" + DisplayType(*resolved) + "`";
        }
    }
    return instances.empty() ? k_Text : k_Text + "\n\nPer conformance:" + instances;
}

// The text between `<` at `open` and its matching `>` split at top-level commas
// (`u8, u64` ->
// {"u8", "u64"}); empty when unbalanced.
auto SplitTypeArgs(std::string_view text, size_t open) -> std::vector<std::string>
{
    std::vector<std::string> args;
    std::string current;
    int depth = 0;
    for (size_t i = open; i < text.size(); ++i)
    {
        const char k_C = text[i];
        if (k_C == '<' && depth++ == 0)
        {
            continue;
        }
        if (k_C == '>' && --depth == 0)
        {
            args.push_back(current);
            return args;
        }
        if (k_C == ',' && depth == 1)
        {
            args.push_back(current);
            current.clear();
            continue;
        }
        if (k_C != ' ' || !current.empty())
        {
            current += k_C;
        }
    }
    return {};
}

} // namespace

auto GenericSites(const Module& module, const std::vector<Token>& tokens) -> std::vector<GenericSite>
{
    std::vector<GenericSite> sites;
    const auto k_Add =
        [&](const std::vector<GenericParam>& params, std::string_view owner, size_t scopeEnd, bool constChecked = false)
    {
        for (const auto& param : params)
        {
            sites.push_back({&param, owner, scopeEnd, constChecked});
        }
    };
    // The real end, found once per declaration, so hovers past it prune the site
    // (no rescan).
    const auto k_EndOf = [&](const std::vector<GenericParam>& params, bool braced)
    {
        return params.empty() ? 0 : DeclarationEnd(tokens, params.back().m_Span.m_End, braced);
    };
    for (const auto& function : module.m_Functions)
    {
        k_Add(function.m_Generics, function.m_Name, function.m_Body ? function.m_Body->m_Span.m_End : 0, true);
    }
    for (const auto& structure : module.m_Structures)
    {
        if (!structure.m_InstanceOf)
        {
            k_Add(structure.m_Generics, structure.m_Name, k_EndOf(structure.m_Generics, true), true);
        }
    }
    for (const auto& enumeration : module.m_Enumerations)
    {
        if (!enumeration.m_InstanceOf)
        {
            k_Add(enumeration.m_Generics, enumeration.m_Name, k_EndOf(enumeration.m_Generics, true), true);
        }
    }
    // Generic aliases are checked (c5 slice 2, D474): the uses run to the alias's
    // `;`.
    for (const auto& alias : module.m_Aliases)
    {
        k_Add(alias.m_Generics, alias.m_Name, k_EndOf(alias.m_Generics, false));
    }
    return sites;
}

// Word tokens spelling the parameter after its declaration and up to the fn
// body's end, not after a `.` (a member of that name). Shadowing is impossible:
// a local cannot be named like a type parameter in type position, and value
// names are lowercase by convention only, so a value named `T` would also match
// (rare; accepted).
auto GenericUses(const std::vector<Token>& tokens, const GenericSite& site) -> std::vector<Span>
{
    std::vector<Span> uses;
    const auto& param = *site.m_Param;
    if (site.m_ScopeEnd == 0 || (param.m_ConstType && !site.m_ConstChecked))
    {
        return uses;
    }
    auto at = std::lower_bound(tokens.begin(), tokens.end(), param.m_Span.m_End,
                               [](const Token& t, size_t offset)
                               {
                                   return t.m_Span.m_Start < offset;
                               });
    for (; at != tokens.end() && at->m_Span.m_End <= site.m_ScopeEnd; ++at)
    {
        if (at->m_Kind == Token::Kind::Word && at->m_Text == param.m_Name &&
            (at == tokens.begin() || (std::prev(at)->m_Text != "." && std::prev(at)->m_Text != "::")))
        {
            uses.push_back(at->m_Span);
        }
    }
    return uses;
}

// A generic struct / enum name written with arguments (`Pair<u8, u64>`, c5
// D471): the instance's text (args as written, `, `-joined) and its layout when
// the checker made it. The instance is found by its key suffix `<args>` among
// the instances of the hovered template; args naming a nominal type are written
// unqualified but keyed qualified, so both sides are compared with module
// prefixes dropped (c-fmt-generics2).
auto DescribeInstance(const Analysis& analysis, size_t offset, const SymbolReference& found)
    -> std::optional<InstanceHover>
{
    if ((found.m_Kind != SymbolReference::Kind::Structure && found.m_Kind != SymbolReference::Kind::Enumeration) ||
        !analysis.m_Program)
    {
        return std::nullopt;
    }
    const auto& tokens = analysis.m_Layout.m_Tokens;
    const auto k_At = std::partition_point(tokens.begin(), tokens.end(),
                                           [&](const Token& t)
                                           {
                                               return t.m_Span.m_End <= offset;
                                           });
    if (k_At == tokens.end() || k_At->m_Kind != Token::Kind::Word || k_At + 1 == tokens.end() || k_At[1].m_Text != "<")
    {
        return std::nullopt;
    }
    std::string args;
    int depth = 0;
    for (auto t = k_At + 1; t != tokens.end() && t->m_Kind != Token::Kind::End; ++t)
    {
        const int k_Closes = t->m_Text == ">" ? 1 : t->m_Text == ">>" ? 2 : 0;
        if (t->m_Text == "<")
        {
            if (depth++ == 0)
            {
                continue;
            }
        }
        else if (k_Closes)
        {
            depth -= k_Closes;
            if (depth < 0)
            {
                return std::nullopt;
            }
            if (depth == 0)
            {
                args += std::string(static_cast<size_t>(k_Closes - 1), '>');
                break;
            }
        }
        else if (t->m_Text == ";" || t->m_Text == "{" || t->m_Text == "(")
        {
            return std::nullopt; // a comparison, not type arguments
        }
        args += t->m_Text == "," ? ", " : t->m_Text;
    }
    if (depth != 0 || args.empty())
    {
        return std::nullopt;
    }
    InstanceHover out{k_At->m_Text + "<" + args + ">", {}};
    if (k_At != tokens.begin() &&
        (k_At[-1].m_Text == "struct" || k_At[-1].m_Text == "enum" || k_At[-1].m_Text == "union"))
    {
        return out; // the template's own header `struct Pair<A, B>`: no instance
    }
    // Nominal args are keyed qualified (`main.Pair<main.Opt<u8>, u32>`) but
    // written bare or as `dep::Opt`: qualify the written args the way the checker
    // keys them (current module's nominal -> `main.Opt`, imported symbol /
    // `alias::Name` -> its unit's module), so `a.Opt` and `b.Opt` instances stay
    // distinct (c-generic-methods; was prefixes dropped both sides).
    const auto& program = *analysis.m_Program;
    const auto& unit = *program.m_Units[0];
    const auto k_ModuleOf = [&](size_t index) -> const std::string*
    {
        return index < program.m_Units.size() ? &program.m_Units[index]->m_Module.m_Name : nullptr;
    };
    const auto k_LocalNominal = [&](std::string_view name)
    {
        const auto k_Named = [&](const auto& d)
        {
            return d.m_Name == name && !d.m_InstanceOf;
        };
        return std::ranges::any_of(unit.m_Module.m_Structures, k_Named) ||
               std::ranges::any_of(unit.m_Module.m_Enumerations, k_Named);
    };
    const auto k_Qualified = [&](std::string_view text)
    {
        std::string out;
        const auto k_WordChar = [](char c)
        {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
        };
        for (size_t i = 0; i < text.size();)
        {
            if (!k_WordChar(text[i]))
            {
                out += text[i++];
                continue;
            }
            size_t end = i;
            while (end < text.size() && k_WordChar(text[end]))
            {
                ++end;
            }
            const std::string k_Word(text.substr(i, end - i));
            if (text.substr(end, 2) == "::")
            { // `dep::Opt`: the import alias's module
                const auto k_Alias = unit.m_Imports.find(k_Word);
                const auto* name = k_Alias != unit.m_Imports.end() ? k_ModuleOf(k_Alias->second) : nullptr;
                out += (name ? *name : k_Word) + ".";
                i = end + 2;
                continue;
            }
            const bool k_Member = !out.empty() && out.back() == '.';
            if (const auto k_Symbol = unit.m_ImportedSymbols.find(k_Word);
                !k_Member && k_Symbol != unit.m_ImportedSymbols.end() &&
                (k_Symbol->second.m_Kind == Unit::ImportedSymbol::Kind::Structure ||
                 k_Symbol->second.m_Kind == Unit::ImportedSymbol::Kind::Enumeration))
            {
                const auto* name = k_ModuleOf(k_Symbol->second.m_Unit);
                out += (name ? *name + "." : std::string()) + k_Symbol->second.m_Name;
            }
            else if (!k_Member && k_LocalNominal(k_Word))
            {
                out += unit.m_Module.m_Name + "." + k_Word;
            }
            else
            {
                out += k_Word;
            }
            i = end;
        }
        return out;
    };
    const auto k_Suffix = k_Qualified("<" + args + ">");
    const auto k_Matches = [&](const std::string& key, Span templateSpan)
    {
        const auto k_Open = key.find('<');
        return templateSpan.m_Start <= found.m_Declaration.m_Start && found.m_Declaration.m_End <= templateSpan.m_End &&
               k_Open != std::string::npos && k_Open > 0 && std::string_view(key).substr(k_Open) == k_Suffix;
    };
    std::optional<std::string> key;
    if (found.m_Kind == SymbolReference::Kind::Structure && program.m_Structures)
    {
        for (const auto& [k_Name, k_Structure] : *program.m_Structures)
        {
            if (k_Structure->m_InstanceOf && k_Matches(k_Name, k_Structure->m_InstanceOf->m_Span))
            {
                key = k_Name;
                break;
            }
        }
    }
    else if (program.m_Enumerations)
    {
        for (const auto& [k_Name, k_Enumeration] : *program.m_Enumerations)
        {
            if (k_Enumeration->m_InstanceOf && k_Matches(k_Name, k_Enumeration->m_InstanceOf->m_Span))
            {
                key = k_Name;
                break;
            }
        }
    }
    if (key && program.m_NominalLayouts)
    {
        if (const auto k_Layout = program.m_NominalLayouts->find(*key); k_Layout != program.m_NominalLayouts->end())
        {
            out.m_Facts = "Instance `" + out.m_Text + "`: size " + std::to_string(k_Layout->second.m_Size) +
                          ", align " + std::to_string(k_Layout->second.m_Align) + " (" + analysis.m_Target + ")";
        }
    }
    if (out.m_Facts.empty())
    {
        out.m_Facts = "Instance `" + out.m_Text + "`.";
    }
    return out;
}

// The generic parameter under `offset`: its declaration or a use (`at`), or the
// `Name` of a use `T.Name` (c-fmt-generics2: `projection` = that word's span,
// `at` = the `T`).
auto GenericAt(const Analysis& analysis, size_t offset) -> std::optional<GenericHit>
{
    if (!analysis.m_Program || analysis.m_Program->m_Units.empty())
    {
        return std::nullopt;
    }
    const auto& tokens = analysis.m_Layout.m_Tokens;
    const auto k_Inside = [&](Span span)
    {
        return span.m_Start <= offset && offset < span.m_End;
    };
    const auto& unit = *analysis.m_Program->m_Units[0];
    for (const auto& site : GenericSites(unit.m_Module, tokens))
    {
        const auto& param = *site.m_Param;
        if (k_Inside(param.m_Span))
        {
            return GenericHit{site, &unit, param.m_Span, std::nullopt};
        }
        if (offset < param.m_Span.m_End || offset >= site.m_ScopeEnd)
        {
            continue;
        }
        for (const auto& use : GenericUses(tokens, site))
        {
            if (k_Inside(use))
            {
                return GenericHit{site, &unit, use, std::nullopt};
            }
            const auto k_Next = std::partition_point(tokens.begin(), tokens.end(),
                                                     [&](const Token& t)
                                                     {
                                                         return t.m_Span.m_Start < use.m_End;
                                                     });
            if (k_Next != tokens.end() && (k_Next->m_Text == "." || k_Next->m_Text == "::") && k_Next + 1 != tokens.end() &&
                k_Next[1].m_Kind == Token::Kind::Word && k_Inside(k_Next[1].m_Span))
            {
                return GenericHit{site, &unit, use, k_Next[1].m_Span};
            }
        }
    }
    return std::nullopt;
}

// The bound interface of `param` declaring associated type `name`, that `type
// Name;` declaration and the file declaring it; interface null = no bound
// declares it. This module first (bare `Show`), then imported units
// (`shapes::Show`) (c-static-assert-ed; was units[0] only).
// `declaring` = the unit whose source declares `param` (c-static-assert-ed2
// nit: was units[0]).
auto BoundDeclaring(const Program& program, const Unit& declaring, const GenericParam& param, std::string_view name)
    -> BoundHit
{
    for (const auto& bound : param.m_Bounds)
    {
        const auto [k_Interface, k_Home] = InterfaceNamed(program, declaring, bound);
        if (!k_Interface)
        {
            continue;
        }
        for (const auto& type : k_Interface->m_Types)
        {
            if (type.m_Name == name)
            {
                return {k_Interface, &type, k_Home->m_Source->m_Path};
            }
        }
    }
    return {};
}

// A generic parameter's name (D559): `T: Hash + Eq` / `const N: usize` and its
// status; a use inside its fn hovers the same (D468); `T.Name` hovers the
// projection (c-fmt-generics2).
auto Server::GenericSite(Analysis& analysis, size_t offset) -> std::optional<std::pair<Span, std::string>>
{
    const auto k_Hit = GenericAt(analysis, offset);
    if (!k_Hit)
    {
        return std::nullopt;
    }
    const auto& site = k_Hit->m_Site;
    const auto& param = *site.m_Param;
    const Span k_At = k_Hit->m_At;
    if (k_Hit->m_Projection && analysis.m_Program)
    {
        const auto& source = analysis.m_Source->m_Text;
        const auto k_Name =
            source.substr(k_Hit->m_Projection->m_Start, k_Hit->m_Projection->m_End - k_Hit->m_Projection->m_Start);
        return std::make_pair(*k_Hit->m_Projection, ProjectionHover(*analysis.m_Program, *k_Hit->m_Unit, param,
                                                                    site.m_Owner, std::string(k_Name)));
    }
    {
        std::string code;
        if (param.m_ConstType)
        {
            code = "const " + param.m_Name + ": " + DisplayType(*param.m_ConstType);
        }
        else
        {
            code = (param.m_Linear ? "linear " : "") + param.m_Name; // D-C216 prefix
            for (size_t i = 0; i < param.m_Bounds.size(); ++i)
            {
                code += (i ? " + " : ": ") + param.m_Bounds[i];
            }
        }
        const bool k_Checked = site.m_ScopeEnd != 0 && (!param.m_ConstType || site.m_ConstChecked);
        return std::make_pair(k_At, "```agni\n" + code + "\n```\n\n" +
                                        (param.m_ConstType ? "Const parameter" : "Type parameter") + " of `" +
                                        std::string(site.m_Owner) + (k_Checked ? "`." : "`. Not checked yet (E0901)."));
    }
}

// `p.swap(..)` / `Pair<u8, u64>.make(..)` on a method of a generic struct (c5
// slice 3, D476): the signature with the receiver instance's args substituted
// for the template's params, as `Pair<u8, u64>.swap(self: main::Pair<u8, u64>,
// x: u64): ...` (c-generic-methods). The args come from the written `<..>`
// before `.m` or from the receiver local's / field's type.
auto MethodInstanceNote(const Analysis& analysis, const SymbolReference& found,
                        const std::function<std::optional<SymbolReference>(size_t)>& resolve)
    -> std::optional<std::string>
{
    if ((found.m_Kind != SymbolReference::Kind::Function && found.m_Kind != SymbolReference::Kind::Method) ||
        !analysis.m_Program)
    {
        return std::nullopt;
    }
    const auto k_Line = found.m_Detail.substr(found.m_Detail.rfind('\n') + 1);
    std::string_view restLine = k_Line;
    for (;;)
    {
        if (restLine.starts_with("pub "))
        {
            restLine.remove_prefix(4);
        }
        else if (restLine.starts_with("unsafe "))
        {
            restLine.remove_prefix(7);
        }
        else if (restLine.starts_with("mut "))
        {
            restLine.remove_prefix(4);
        }
        else if (restLine.starts_with("move "))
        {
            restLine.remove_prefix(5);
        }
        else
        {
            break;
        }
    }
    if (!restLine.starts_with("fn "))
    {
        return std::nullopt;
    }
    const auto k_OpenParen = restLine.find('(');
    if (k_OpenParen == std::string_view::npos)
    {
        return std::nullopt;
    }
    // `fn Pair.map<U>(..)` / `fn Pair::make(..)` -> `Pair.map` / `Pair.make`.
    auto rawName = std::string(restLine.substr(3, k_OpenParen - 3));
    rawName = rawName.substr(0, rawName.find('<'));
    std::string name;
    name.reserve(rawName.size());
    for (size_t i = 0; i < rawName.size(); ++i)
    {
        if (i + 1 < rawName.size() && rawName[i] == ':' && rawName[i + 1] == ':')
        {
            name += '.';
            ++i;
        }
        else
        {
            name += rawName[i];
        }
    }
    const Function* method = nullptr;
    for (const auto& unit : analysis.m_Program->m_Units)
    {
        if (unit->m_Source->m_Path != found.m_Target)
        {
            continue;
        }
        for (const auto& function : unit->m_Module.m_Functions)
        {
            if (function.m_OwnerGenerics > 0 && function.m_Name == name &&
                function.m_Span.m_Start <= found.m_Declaration.m_Start &&
                found.m_Declaration.m_End <= function.m_Span.m_End)
            {
                method = &function;
            }
        }
    }
    if (!method || method->m_Generics.size() < method->m_OwnerGenerics)
    {
        return std::nullopt;
    }
    const auto& tokens = analysis.m_Layout.m_Tokens;
    const auto k_At = std::partition_point(tokens.begin(), tokens.end(),
                                           [&](const Token& t)
                                           {
                                               return t.m_Span.m_End <= found.m_Span.m_Start;
                                           });
    if (k_At == tokens.end() || k_At - tokens.begin() < 2 || (k_At[-1].m_Text != "." && k_At[-1].m_Text != "::"))
    {
        return std::nullopt;
    }
    const auto& text = analysis.m_Source->m_Text;
    std::vector<std::string> args;
    if (k_At[-2].m_Text == ">" || k_At[-2].m_Text == ">>")
    {
        int depth = 0; // walk back to the `<` matching the `>` before `.m`
        for (auto t = k_At - 2;; --t)
        {
            depth += t->m_Text == ">" ? 1 : t->m_Text == ">>" ? 2 : t->m_Text == "<" ? -1 : 0;
            if (depth == 0)
            {
                args = SplitTypeArgs(text, t->m_Span.m_Start);
                break;
            }
            if (t == tokens.begin() || t->m_Text == ";" || t->m_Text == "{")
            {
                return std::nullopt;
            }
        }
    }
    else if (k_At[-2].m_Kind == Token::Kind::Word)
    {
        const auto k_Receiver = resolve(k_At[-2].m_Span.m_Start);
        if (!k_Receiver ||
            (k_Receiver->m_Kind != SymbolReference::Kind::Local && k_Receiver->m_Kind != SymbolReference::Kind::Field))
        {
            return std::nullopt;
        }
        const auto k_TypeLine = k_Receiver->m_Detail.substr(k_Receiver->m_Detail.rfind('\n') + 1);
        const auto k_Colon = k_TypeLine.find(": ");
        const auto k_Open = k_Colon == std::string::npos ? k_Colon : k_TypeLine.find('<', k_Colon);
        if (k_Open != std::string::npos)
        {
            args = SplitTypeArgs(k_TypeLine, k_Open);
        }
    }
    if (args.size() != method->m_OwnerGenerics)
    {
        return std::nullopt;
    }
    const auto k_IsWord = [](char c)
    {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    };
    std::string signature;
    const auto k_Rest = k_Line.substr(k_Line.find('('));
    for (size_t i = 0; i < k_Rest.size();)
    {
        if (!k_IsWord(k_Rest[i]))
        {
            signature += k_Rest[i++];
            continue;
        }
        size_t end = i;
        while (end < k_Rest.size() && k_IsWord(k_Rest[end]))
        {
            ++end;
        }
        const auto k_Word = k_Rest.substr(i, end - i);
        const bool k_Member = i > 0 && (k_Rest[i - 1] == '.' || k_Rest[i - 1] == ':');
        std::string replaced = k_Word;
        for (size_t g = 0; g < method->m_OwnerGenerics && !k_Member; ++g)
        {
            if (method->m_Generics[g].m_Name == k_Word)
            {
                replaced = args[g];
            }
        }
        signature += replaced;
        i = end;
    }
    const auto k_Dot = name.rfind('.');
    std::string owner = name.substr(0, k_Dot) + "<";
    for (size_t g = 0; g < args.size(); ++g)
    {
        owner += (g ? ", " : "") + args[g];
    }
    return "At this call: `" + owner + ">" + name.substr(k_Dot) + signature + "`";
}

} // namespace Agni::Lsp
