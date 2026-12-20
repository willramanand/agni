#pragma once

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

#include "source/Span.hpp"
#include "syntax/Token.hpp"

namespace Agni
{

struct SyntaxLayout
{
    enum class Role
    {
        None,
        Prefix,
        Suffix,
        AngleOpen,
        AngleClose,
        Block,
        Members,
        Enum,
        Match,
        List,
        Control,
        Tight,
        IfArm // an `if` expression arm: one line when the whole chain fits as
              // values only
    };
    // Logical tokens include parser splits such as nested generic closers and '>
    // ='.
    std::vector<Token> m_Tokens;
    std::vector<std::pair<size_t, Role>> m_Roles;
    // Byte spans of every parsed type path (identifier segments joined by '::').
    std::vector<Span> m_TypePaths = {};
    void Mark(size_t byte, Role role)
    {
        if (m_Roles.empty() || m_Roles.back().first < byte)
        {
            m_Roles.push_back({byte, role});
            return;
        }
        const auto k_At = std::lower_bound(m_Roles.begin(), m_Roles.end(), byte,
                                           [](const auto& entry, size_t position)
                                           {
                                               return entry.first < position;
                                           });
        if (k_At != m_Roles.end() && k_At->first == byte)
        {
            k_At->second = role;
        }
        else
        {
            m_Roles.insert(k_At, {byte, role});
        }
    }
    [[nodiscard]]
    auto RoleAt(size_t byte) const -> Role
    {
        const auto k_At = std::lower_bound(m_Roles.begin(), m_Roles.end(), byte,
                                           [](const auto& entry, size_t position)
                                           {
                                               return entry.first < position;
                                           });
        return k_At != m_Roles.end() && k_At->first == byte ? k_At->second : Role::None;
    }
};

} // namespace Agni
