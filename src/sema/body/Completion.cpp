#include "sema/body/Completion.hpp"

#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/BindingScopes.hpp"
#include "sema/body/Symbols.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/types/Aliases.hpp"

namespace Agni
{

// The completion probe to fill when `name` (a '.'-joined path) ends in the
// probe identifier inside the root unit and nothing was recorded yet (D207);
// null otherwise.
auto OpenProbe(const Program& program, const Unit& unit, std::string_view name) -> CompletionProbe*
{
    if (!program.m_Resolutions || !program.m_Resolutions->m_Probing ||
        program.m_Resolutions->m_Probe.m_Kind != CompletionProbe::Kind::None || program.m_Units.empty() ||
        program.m_Units.front().get() != &unit)
    {
        return nullptr;
    }
    const auto k_Dot = name.find_last_of('.');
    const auto k_Last = k_Dot == std::string_view::npos ? name : name.substr(k_Dot + 1);
    return k_Last == k_ProbeIdentifier ? &program.m_Resolutions->m_Probe : nullptr;
}

namespace
{
// Completion probe hooks (D207): called on lookup failure paths before the
// failure reports. A type-qualifier (`Struct`, `m::Enum`, an alias of either)
// as a nominal key; empty if none.
auto ProbeNominal(Program& program, Unit& unit, const std::string& name) -> std::string
{
    if (const auto k_Alias = FindVisibleAlias(program, unit, name); k_Alias && k_Alias->m_Alias.m_Resolved)
    {
        return k_Alias->m_Alias.m_Resolved->m_Name;
    }
    const Module* target = &unit.m_Module;
    auto member = name;
    if (auto selected = FindModuleMember(program, unit, name))
    {
        target = selected->first;
        member = selected->second;
    }
    else if (name.find('.') != std::string::npos)
    {
        return {};
    }
    return target->m_Name + '.' + member;
}

} // namespace
// A name or call path that failed to resolve.
void ProbeName(Program& program, Unit& unit, const BindingScopes& scopes, const BodySymbols& symbols,
               const std::string& name)
{
    auto* probe = OpenProbe(program, unit, name);
    if (!probe)
    {
        return;
    }
    const auto k_Dot = name.find_last_of('.');
    if (k_Dot == std::string::npos)
    {
        probe->m_Kind = CompletionProbe::Kind::Scope;
        std::set<std::string> seen;
        // scopes[0] holds module constants; the editor lists module items itself.
        for (size_t i = scopes.Size(); i-- > 1;)
        {
            std::vector<std::pair<std::string, std::string>> level;
            for (const auto& [k_Local, k_Binding] : scopes[i])
            {
                if (!seen.insert(k_Local).second)
                {
                    continue;
                }
                const auto* declared = symbols.DeclarationFor(k_Binding.m_Id);
                level.emplace_back(k_Local, declared ? declared->m_Detail
                                                     : std::string(k_Binding.m_Mut ? "var " : "let ") + k_Local + ": " +
                                                           DisplayDiagnosticType(program, k_Binding.m_Type));
            }
            std::ranges::sort(level,
                              [](const auto& a, const auto& b)
                              {
                                  return a.first < b.first;
                              });
            for (auto& [local, detail] : level)
            {
                probe->m_Locals.push_back({std::move(local), std::move(detail)});
            }
        }
        return;
    }
    const auto k_Prefix = name.substr(0, k_Dot);
    if (const auto* target = ExactModule(program, unit, k_Prefix))
    {
        probe->m_Kind = CompletionProbe::Kind::Module;
        probe->m_Module = target->m_Name;
        return;
    }
    const auto k_Key = ProbeNominal(program, unit, k_Prefix);
    if (program.m_Enumerations->contains(k_Key))
    {
        probe->m_Kind = CompletionProbe::Kind::Variant;
        probe->m_Type = k_Key;
    }
    else if (program.m_Structures->contains(k_Key))
    {
        probe->m_Kind = CompletionProbe::Kind::TypeMember;
        probe->m_Type = k_Key;
    }
}
// `value.probe` / `value.probe()`: members of the value's (dereferenced) type.
void ProbeMember(const Program& program, const Unit& unit, Type type, const std::string& name)
{
    auto* probe = OpenProbe(program, unit, name);
    if (!probe)
    {
        return;
    }
    while (type.Reference() || type.m_Form == Type::Form::Owner)
    {
        type = *type.m_Element;
    }
    probe->m_Kind = CompletionProbe::Kind::Member;
    probe->m_Array = type.m_Form == Type::Form::Array;
    probe->m_Type =
        program.m_Structures->contains(type.m_Name) ? std::string(type.m_Name) : DisplayDiagnosticType(program, type);
}
void ProbeVariant(const Program& program, const Unit& unit, const Enumeration& enumeration, const std::string& name)
{
    if (auto* probe = OpenProbe(program, unit, name))
    {
        probe->m_Kind = CompletionProbe::Kind::Variant;
        probe->m_Type = enumeration.m_Type.m_Name;
    }
}
void ProbeInitializer(const Program& program, const Unit& unit, const Expr& e, size_t field)
{
    if (auto* probe = OpenProbe(program, unit, e.m_FieldNames[field]))
    {
        probe->m_Kind = CompletionProbe::Kind::InitializerField;
        probe->m_Type = e.m_Type.m_Name;
        for (size_t i = 0; i < e.m_FieldNames.size(); ++i)
        {
            if (i != field)
            {
                probe->m_Given.push_back(e.m_FieldNames[i]);
            }
        }
    }
}

} // namespace Agni
