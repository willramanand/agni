#include "sema/passes/DeclarationRecovery.hpp"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"

namespace Agni
{

auto IsPoisonedNominal(const Program& program, const Type& type) -> bool
{
    if (const auto k_Found = program.m_Enumerations->find(type.m_Name); k_Found != program.m_Enumerations->end())
    {
        return k_Found->second->m_Poisoned;
    }
    const auto k_Found = program.m_Structures->find(type.m_Name);
    return k_Found != program.m_Structures->end() && k_Found->second->m_Poisoned;
}

namespace
{
// Resolved types are bounded by the type nesting limit, so the recursion is
// too.
auto MentionsPoisoned(const Program& program, const Type& type) -> bool
{
    return IsPoisonedNominal(program, type) || (type.m_Element && MentionsPoisoned(program, *type.m_Element)) ||
           (type.m_Error && MentionsPoisoned(program, *type.m_Error));
}
} // namespace

void DeclarationRecovery::Propagate(Program& program)
{
    if (m_Poisonings == m_Propagated)
    {
        return;
    }
    const auto k_Fields = [&](const std::vector<Field>& list)
    {
        return std::any_of(list.begin(), list.end(),
                           [&](const Field& field)
                           {
                               return MentionsPoisoned(program, field.m_Type);
                           });
    };
    bool changed = true;
    while (changed)
    {
        changed = false;
        for (const auto& unit : program.m_Units)
        {
            for (auto& structure : unit->m_Module.m_Structures)
            {
                if (!structure.m_Poisoned && k_Fields(structure.m_Fields))
                {
                    structure.m_Poisoned = changed = true;
                }
            }
            for (auto& enumeration : unit->m_Module.m_Enumerations)
            {
                if (!enumeration.m_Poisoned && std::any_of(enumeration.m_Variants.begin(), enumeration.m_Variants.end(),
                                                           [&](const Variant& variant)
                                                           {
                                                               return k_Fields(variant.m_Fields);
                                                           }))
                {
                    enumeration.m_Poisoned = changed = true;
                }
            }
        }
    }
    for (const auto& unit : program.m_Units)
    {
        for (auto& alias : unit->m_Module.m_Aliases)
        {
            alias.m_Poisoned = alias.m_Poisoned || (alias.m_Resolved && MentionsPoisoned(program, *alias.m_Resolved));
        }
        for (auto& function : unit->m_Module.m_Functions)
        {
            function.m_Poisoned = function.m_Poisoned || MentionsPoisoned(program, function.m_Result) ||
                                  std::any_of(function.m_Parameters.begin(), function.m_Parameters.end(),
                                              [&](const Parameter& p)
                                              {
                                                  return MentionsPoisoned(program, p.m_Type);
                                              });
        }
        for (const auto& fp : unit->m_Module.m_SynthesizedMethods)
        {
            fp->m_Poisoned = fp->m_Poisoned || MentionsPoisoned(program, fp->m_Result) ||
                             std::any_of(fp->m_Parameters.begin(), fp->m_Parameters.end(),
                                         [&](const Parameter& p)
                                         {
                                             return MentionsPoisoned(program, p.m_Type);
                                         });
        }
    }
    m_Propagated = m_Poisonings;
}

void DeclarationRecovery::PoisonActive(Program& program, const std::set<std::string>& active)
{
    for (const auto& name : active)
    {
        bool* poisoned = nullptr;
        if (const auto k_Found = program.m_Enumerations->find(name); k_Found != program.m_Enumerations->end())
        {
            poisoned = &k_Found->second->m_Poisoned;
        }
        else if (const auto k_Record = program.m_Structures->find(name); k_Record != program.m_Structures->end())
        {
            poisoned = &k_Record->second->m_Poisoned;
        }
        if (poisoned && !*poisoned)
        {
            *poisoned = true;
            ++m_Poisonings;
        }
    }
}

} // namespace Agni
