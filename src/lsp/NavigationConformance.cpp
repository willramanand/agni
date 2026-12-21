#include "lsp/NavigationConformance.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Server.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "sema/NameLookup.hpp"
#include "source/Span.hpp"

namespace Agni::Lsp
{

// The interface a bound / impl path names from `unit`, as the checker resolves
// it (shared exact_unit, c-static-assert-ed3: was a copy): the parser stores
// `a::b::Show` as `a.b.Show`; the prefix is this module's logical name, an
// import alias or an import path; a bare name = this module's. Interfaces are
// not importable by symbol (E0110), so no imported_symbol step.
auto InterfaceNamed(const Program& program, const Unit& unit, const std::string& path)
    -> std::pair<const Interface*, const Unit*>
{
    const Unit* home = &unit;
    std::string name = path;
    if (const auto k_Dot = path.rfind('.'); k_Dot != std::string::npos)
    {
        name = path.substr(k_Dot + 1);
        home = ExactUnit(program, unit, path.substr(0, k_Dot));
        if (!home)
        {
            return {nullptr, nullptr};
        }
    }
    for (const auto& interface : home->m_Module.m_Interfaces)
    {
        if (interface.m_Name == name)
        {
            return {&interface, home};
        }
    }
    return {nullptr, nullptr};
}

namespace
{

// IS1 C3: the bytes of the word `name` that follows `keyword` from `from` in
// `text` (an interface's name after `interface`), or an empty span.
auto WordAfter(const std::string& text, size_t from, std::string_view keyword, std::string_view name) -> Span
{
    const auto k_Word = [](char c)
    {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    };
    for (auto at = text.find(keyword, from); at != std::string::npos; at = text.find(keyword, at + 1))
    {
        if ((at > 0 && k_Word(text[at - 1])) || k_Word(text[std::min(at + keyword.size(), text.size() - 1)]))
        {
            continue;
        }
        auto start = at + keyword.size();
        while (start < text.size() && !k_Word(text[start]))
        {
            ++start;
        }
        if (text.compare(start, name.size(), name) == 0)
        {
            return {start, start + name.size()};
        }
        return {};
    }
    return {};
}

// The unit whose module holds `interface` (pointer into its interfaces), or
// null.
auto UnitDeclaring(const Program& program, const Interface* interface) -> const Unit*
{
    for (const auto& unit : program.m_Units)
    {
        const auto& all = unit->m_Module.m_Interfaces;
        if (!all.empty() && &all.front() <= interface && interface <= &all.back())
        {
            return unit.get();
        }
    }
    return nullptr;
}

// IS1 C3: `type T.I<A>.Name = X;` -> the `Name` bytes (the word before the
// first `=`).
auto AssociatedNameSpan(const std::string& text, const AssociatedDefinition& definition) -> Span
{
    const auto k_End = std::min(definition.m_Span.m_End, text.size());
    const auto k_Equals = text.find('=', definition.m_Span.m_Start);
    if (k_Equals == std::string::npos || k_Equals >= k_End)
    {
        return {};
    }
    auto stop = k_Equals;
    while (stop > definition.m_Span.m_Start && std::isspace(static_cast<unsigned char>(text[stop - 1])))
    {
        --stop;
    }
    return {stop - std::min(stop, definition.m_Name.size()), stop};
}

// The `fn T.m` methods meeting requirement `requirement` of `owner` in every
// unit: statement
// (`u32 impl I;`, D715) methods through Function::conformance_statement,
// list conformances (`struct S impl I`) through Program::conformance_methods
// (IS1 C3).
auto RequirementMethods(const Program& program, const Interface& owner, const Function& requirement)
    -> std::vector<Location>
{
    std::vector<Location> out;
    std::set<std::pair<std::string, size_t>> seen;
    const auto k_Add = [&](const Unit& unit, const Function& function)
    {
        const auto k_Described = Describe(unit, function);
        if (!seen.emplace(k_Described.m_Target, k_Described.m_Declaration.m_Start).second)
        {
            return;
        }
        Location where;
        where.m_File = k_Described.m_Target;
        where.m_Bytes = k_Described.m_Declaration;
        out.push_back(std::move(where));
    };
    const auto k_Suffix = "." + requirement.m_Name;
    for (const auto& unit : program.m_Units)
    {
        for (const auto& function : unit->m_Module.m_Functions)
        {
            if (!function.m_ConformanceStatement || !function.m_Name.ends_with(k_Suffix) ||
                *function.m_ConformanceStatement >= unit->m_Module.m_StatementRecords.size())
            {
                continue;
            }
            const auto& record = unit->m_Module.m_StatementRecords[*function.m_ConformanceStatement];
            if (InterfaceNamed(program, *unit, record.m_InterfaceType.m_Name).first == &owner)
            {
                k_Add(*unit, function);
            }
        }
    }
    for (const auto& [k_Key, k_Value] : program.m_ConformanceMethods)
    {
        if (std::get<0>(k_Key) != &owner || std::get<3>(k_Key) != requirement.m_Name || !k_Value.first)
        {
            continue;
        }
        for (const auto& unit : program.m_Units)
        {
            const auto& functions = unit->m_Module.m_Functions;
            if (!functions.empty() && k_Value.first >= &functions.front() && k_Value.first <= &functions.back())
            {
                k_Add(*unit, *k_Value.first);
                break;
            }
        }
    }
    return out;
}

auto InterfaceSummary(const Interface& interface) -> std::string
{
    // R5.7b (D840): an `unsafe interface` says so (implementing it is the unsafe
    // act).
    const std::string k_Text = std::string("```agni\n") + (interface.m_UnsafeInterface ? "unsafe " : "") +
                               "interface " + interface.m_Name + "\n```";
    std::string needs;
    for (const auto& type : interface.m_Types)
    {
        needs += (needs.empty() ? "" : ", ") + std::string("`type ") + type.m_Name + "`";
    }
    for (const auto& requirement : interface.m_Requirements)
    {
        needs += (needs.empty() ? "" : ", ") + std::string("`fn ") + requirement.m_Name + "`";
    }
    return needs.empty() ? k_Text : k_Text + "\n\nRequires " + needs + ".";
}

} // namespace

// The interface an associated definition belongs to: its qualifier, else the
// one conformance of its owner in `unit` whose interface declares the name (the
// checker's short-form rule).
auto AssociatedInterface(const Program& program, const Unit& unit, const AssociatedDefinition& definition)
    -> const Interface*
{
    if (definition.m_Interface)
    {
        return InterfaceNamed(program, unit, definition.m_Interface->m_Name).first;
    }
    const std::string k_Owner = definition.m_Owner.m_Name;
    for (const auto& c : unit.m_Module.m_Conformances)
    {
        if (std::string(c.m_Target.m_Name) != k_Owner)
        {
            continue;
        }
        const auto* interface = InterfaceNamed(program, unit, c.m_InterfaceType.m_Name).first;
        if (interface && std::any_of(interface->m_Types.begin(), interface->m_Types.end(),
                                     [&](const AssociatedType& t)
                                     {
                                         return t.m_Name == definition.m_Name;
                                     }))
        {
            return interface;
        }
    }
    return nullptr;
}

// IS1 C3: the requirement(s) `function` meets, as `Drawable.draw` texts: a list
// conformance's method (Program::conformance_methods) or a statement method.
auto SatisfiedRequirements(const Program& program, const Unit& unit, const Function& function)
    -> std::vector<std::string>
{
    std::vector<std::string> out;
    if (function.m_ConformanceStatement && *function.m_ConformanceStatement < unit.m_Module.m_StatementRecords.size())
    {
        const auto& record = unit.m_Module.m_StatementRecords[*function.m_ConformanceStatement];
        if (const auto* interface = InterfaceNamed(program, unit, record.m_InterfaceType.m_Name).first)
        {
            out.push_back(interface->m_Name + "." + function.m_Name.substr(function.m_Name.rfind('.') + 1));
        }
    }
    for (const auto& [k_Key, k_Value] : program.m_ConformanceMethods)
    {
        if (k_Value.first == &function && std::get<0>(k_Key))
        {
            auto text = std::get<0>(k_Key)->m_Name + "." + std::get<3>(k_Key);
            if (std::find(out.begin(), out.end(), text) == out.end())
            {
                out.push_back(std::move(text));
            }
        }
    }
    return out;
}

// IS1 C3 sites with no SymbolReference: a conformance list item / statement
// interface
// (`struct S impl Drawable`, `u32 impl Hash;`), the name of `type T[.I<A>].Name
// = X;` and an interface requirement's name. `targets` = what go-to-definition
// offers (declaration first).
auto FindConformanceSite(const Analysis& analysis, size_t offset) -> std::optional<ConformanceSite>
{
    if (!analysis.m_Program || analysis.m_Program->m_Units.empty())
    {
        return std::nullopt;
    }
    const auto& program = *analysis.m_Program;
    const auto& unit = *program.m_Units[0];
    const auto& text = analysis.m_Source->m_Text;
    const auto k_Contains = [&](Span span)
    {
        return span.m_Start <= offset && offset < span.m_End;
    };
    const auto k_InterfaceLocation = [&](const Interface& interface, const Unit& home)
    {
        Location where;
        where.m_File = home.m_Source->m_Path;
        where.m_Bytes = WordAfter(home.m_Source->m_Text, interface.m_Span.m_Start, "interface", interface.m_Name);
        if (where.m_Bytes.m_End == 0)
        {
            where.m_Bytes = interface.m_Span;
        }
        return where;
    };
    for (const auto& c : unit.m_Module.m_Conformances)
    {
        // The interface path only (is1-c3 review): a type argument (`T` in `impl
        // Into<T>`) is the generic site's / a type reference's, not the
        // interface's.
        Span path = c.m_InterfaceSpan;
        if (const auto k_Open = text.find('<', path.m_Start); k_Open != std::string::npos && k_Open < path.m_End)
        {
            path.m_End = k_Open;
        }
        if (!k_Contains(path))
        {
            continue;
        }
        const auto [k_Interface, k_Home] = InterfaceNamed(program, unit, c.m_InterfaceType.m_Name);
        if (!k_Interface)
        {
            return std::nullopt;
        }
        ConformanceSite site{path, InterfaceSummary(*k_Interface), {}};
        site.m_Note += "\n\n`" + DisplayType(c.m_Target) + "` conforms to `" + DisplayType(c.m_InterfaceType) + "`" +
                       (c.m_Statement ? " (statement)." : " (declaration list).");
        site.m_Targets.push_back(k_InterfaceLocation(*k_Interface, *k_Home));
        return site;
    }
    for (const auto& definition : unit.m_Module.m_AssociatedDefinitions)
    {
        const auto k_Name = AssociatedNameSpan(text, definition);
        if (!k_Contains(k_Name))
        {
            continue;
        }
        const auto* interface = AssociatedInterface(program, unit, definition);
        const auto k_Resolved = definition.m_Resolved ? definition.m_Resolved : definition.m_Type;
        // The head as spelled (is1-c3 review): `Holder.Item`, `u32.Show.Item`, not
        // the internal `main.Holder` nor a dropped `.I<A>` qualifier.
        std::string head = definition.m_Name;
        if (const auto k_Keyword = text.find("type", definition.m_Span.m_Start);
            k_Keyword != std::string::npos && k_Keyword + 4 < k_Name.m_Start)
        {
            auto from = k_Keyword + 4;
            while (from < k_Name.m_Start && std::isspace(static_cast<unsigned char>(text[from])))
            {
                ++from;
            }
            head = text.substr(from, k_Name.m_End - from);
        }
        ConformanceSite site{k_Name, "```agni\ntype " + head + " = " + DisplayType(*k_Resolved) + "\n```", {}};
        if (!interface)
        {
            site.m_Note +=
                "\n\nNo conformance of `" + DisplayType(definition.m_Owner) + "` declares `" + definition.m_Name + "`.";
            return site;
        }
        site.m_Note += "\n\nAssociated type `" + definition.m_Name + "` of `" + DisplayType(definition.m_Owner) +
                       "` for `" + interface->m_Name + "`.";
        const auto* home = UnitDeclaring(program, interface);
        for (const auto& type : interface->m_Types)
        {
            if (type.m_Name == definition.m_Name && home)
            {
                Location where;
                where.m_File = home->m_Source->m_Path;
                where.m_Bytes = type.m_Span;
                site.m_Targets.push_back(std::move(where));
            }
        }
        return site;
    }
    for (const auto& interface : unit.m_Module.m_Interfaces)
    {
        for (const auto& requirement : interface.m_Requirements)
        {
            const auto k_At = Describe(unit, requirement).m_Declaration;
            if (!k_Contains(k_At))
            {
                continue;
            }
            const auto k_Methods = RequirementMethods(program, interface, requirement);
            ConformanceSite site{k_At,
                                 "```agni\n" + interface.m_Name + "." + requirement.m_Name + "\n```\n\nRequirement `" +
                                     requirement.m_Name + "` of interface `" + interface.m_Name + "`, met by " +
                                     std::to_string(k_Methods.size()) +
                                     (k_Methods.size() == 1 ? " method." : " methods."),
                                 {}};
            Location self;
            self.m_File = unit.m_Source->m_Path;
            self.m_Bytes = k_At;
            site.m_Targets.push_back(std::move(self));
            site.m_Targets.insert(site.m_Targets.end(), k_Methods.begin(), k_Methods.end());
            site.m_Requirement = true;
            return site;
        }
    }
    return std::nullopt;
}

// The conformance methods (`fn X.m` for `X impl I`) implementing the interface
// requirement `found` names (its declaration), in every unit; empty when
// `found` is not a requirement (c-static-assert-ed4).
auto InterfaceImplMethods(const std::optional<Program>& program, const SymbolReference& found) -> std::vector<Location>
{
    std::vector<Location> out;
    if (!program || found.m_Kind != SymbolReference::Kind::Function)
    {
        return out;
    }
    const Interface* owner = nullptr;
    const Function* requirement = nullptr;
    for (const auto& unit : program->m_Units)
    {
        if (unit->m_Source->m_Path != found.m_Target)
        {
            continue;
        }
        for (const auto& interface : unit->m_Module.m_Interfaces)
        {
            for (const auto& r : interface.m_Requirements)
            {
                const auto k_At = Describe(*unit, r).m_Declaration;
                if (k_At.m_Start == found.m_Declaration.m_Start && k_At.m_End == found.m_Declaration.m_End)
                {
                    owner = &interface;
                    requirement = &r;
                }
            }
        }
    }
    if (!requirement)
    {
        return out;
    }
    return RequirementMethods(*program, *owner, *requirement);
}

auto Server::RequirementSites(const Analysis& analysis, size_t offset, const SymbolReference* found) const
    -> std::vector<Location>
{
    if (found)
    {
        auto methods = InterfaceImplMethods(analysis.m_Program, *found);
        if (methods.empty())
        {
            return methods;
        }
        Location self;
        self.m_File = found->m_Target;
        self.m_Bytes = found->m_Declaration;
        methods.insert(methods.begin(), std::move(self));
        return methods;
    }
    if (auto site = FindConformanceSite(analysis, offset); site && site->m_Requirement)
    {
        return std::move(site->m_Targets);
    }
    return {};
}

} // namespace Agni::Lsp
