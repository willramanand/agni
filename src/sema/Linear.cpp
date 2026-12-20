#include "sema/Linear.hpp"

#include <cstddef>
#include <string>

#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni
{

namespace
{
// DF.4a: the first linear-root struct inside `type` (depth-capped: `own` makes
// types recursive).
auto LinearRootStructure(const Program& program, const Type& type, int depth) -> const Structure*
{
    if (depth > 32 || !type.ContainsLinear())
    {
        return nullptr;
    }
    if (type.m_Form == Type::Form::Named)
    {
        if (const auto k_S = program.m_Structures->find(type.m_Name); k_S != program.m_Structures->end())
        {
            if (type.m_Traits->m_LinearRoot)
            {
                return k_S->second;
            }
            for (const auto& field : k_S->second->m_Fields)
            {
                if (const auto* found = LinearRootStructure(program, field.m_Type, depth + 1))
                {
                    return found;
                }
            }
        }
        else if (const auto k_E = program.m_Enumerations->find(type.m_Name); k_E != program.m_Enumerations->end())
        {
            for (const auto& variant : k_E->second->m_Variants)
            {
                for (const auto& field : variant.m_Fields)
                {
                    if (const auto* found = LinearRootStructure(program, field.m_Type, depth + 1))
                    {
                        return found;
                    }
                }
            }
        }
        return nullptr;
    }
    for (const Type* inner : {type.m_Element.get(), type.m_Error.get()})
    {
        if (inner)
        {
            if (const auto* found = LinearRootStructure(program, *inner, depth + 1))
            {
                return found;
            }
        }
    }
    return nullptr;
}
} // namespace
auto LinearConsumeHint(const Program& program, const Type& type) -> std::string
{
    std::string hint = "; consume it by moving it (a by-value parameter or field, or a return)";
    const Structure* root = LinearRootStructure(program, type, 0);
    if (!root)
    {
        return hint;
    }
    const Structure* declared = root->m_InstanceOf ? root->m_InstanceOf : root;
    hint += " or with ";
    if (declared->m_LinearConsumers.empty())
    {
        hint += "a by-value `self` method of ";
        hint += declared->m_Name;
        hint += " in its module";
        return hint;
    }
    for (size_t i = 0; i < declared->m_LinearConsumers.size(); ++i)
    {
        hint += i == 0 ? "" : " / ";
        hint += declared->m_LinearConsumers[i];
    }
    return hint;
}

} // namespace Agni
