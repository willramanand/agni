#pragma once

#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace Agni
{
// A checked type can name a whole path such as U.Middle.Inner. Each
// member comes from the previous member's bound. An open receiver
// carries the remaining path intact to the next substitution.
template <class Project>
auto ProjectMembers(const GenericParam& owner, Type actual, std::string_view path, Project project,
                    void (*charge)(uint64_t) = nullptr) -> std::optional<Type>
{
    const GenericParam* bound = &owner;
    while (!path.empty())
    {
        const auto k_Dot = actual.m_Form == Type::Form::Parameter ? std::string_view::npos : path.find('.');
        const std::string k_Member(path.substr(0, k_Dot));
        actual = project(*bound, actual, k_Member);
        if (k_Dot == std::string_view::npos)
        {
            break;
        }
        path.remove_prefix(k_Dot + 1);
        const GenericParam* next = nullptr;
        for (const auto& [k_Name, k_Interface] : bound->m_Interfaces)
        {
            if (!k_Interface)
            {
                continue;
            }
            if (charge)
            {
                charge(1 + k_Interface->m_Types.size());
            }
            for (const auto& type : k_Interface->m_Types)
            {
                if (type.m_Name == k_Member && !type.m_Bound.empty())
                {
                    next = &type.m_Bound.front();
                    break;
                }
            }
            if (next)
            {
                break;
            }
        }
        if (!next)
        {
            return std::nullopt;
        }
        bound = next;
    }
    return actual;
}
} // namespace Agni
