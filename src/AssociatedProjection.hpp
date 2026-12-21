#pragma once

#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace Agni {
// A checked type can name a whole path such as U.Middle.Inner. Each
// member comes from the previous member's bound. An open receiver
// carries the remaining path intact to the next substitution.
template <class Project>
std::optional<Type> project_members(const GenericParam& owner, Type actual, std::string_view path,
                                    Project project, void (*charge)(uint64_t) = nullptr) {
    const GenericParam* bound = &owner;
    while (!path.empty()) {
        const auto dot = actual.m_Form == Type::Form::Parameter ? std::string_view::npos : path.find('.');
        const std::string member(path.substr(0, dot));
        actual = project(*bound, actual, member);
        if (dot == std::string_view::npos) {
            break;
        }
        path.remove_prefix(dot + 1);
        const GenericParam* next = nullptr;
        for (const auto& [_, interface] : bound->m_Interfaces) {
            if (!interface) {
                continue;
            }
            if (charge) {
                charge(1 + interface->m_Types.size());
            }
            for (const auto& type : interface->m_Types) {
                if (type.m_Name == member && !type.m_Bound.empty()) {
                    next = &type.m_Bound.front();
                    break;
                }
            }
            if (next) {
                break;
            }
        }
        if (!next) {
            return std::nullopt;
        }
        bound = next;
    }
    return actual;
}
} // namespace Agni
