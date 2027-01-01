#pragma once

#include <algorithm>
#include <cstddef>
#include <optional>

#include "model/Arena.hpp"
#include "model/Ast.hpp"

namespace Agni
{

inline auto IsPureConstantExpr(const Expr& e) -> bool
{
    if (e.m_Kind == Expr::Kind::Integer || e.m_Kind == Expr::Kind::Float || e.m_Kind == Expr::Kind::Boolean ||
        e.m_Kind == Expr::Kind::Null)
    {
        return true;
    }
    if (e.m_Kind == Expr::Kind::Present)
    {
        return e.m_Args.size() == 1 && e.m_Args[0] && IsPureConstantExpr(*e.m_Args[0]);
    }
    if (e.m_Kind == Expr::Kind::Unary)
    {
        return static_cast<bool>(e.m_Constant) || e.m_FloatingConstant.has_value();
    }
    if (e.m_Kind == Expr::Kind::Variant || e.m_Kind == Expr::Kind::Initializer)
    {
        if (e.m_UpdateBase)
        {
            return false;
        }
        return std::ranges::all_of(e.m_Args,
                                   [](const E& arg)
                                   {
                                       return arg && IsPureConstantExpr(*arg);
                                   });
    }
    if (e.m_Kind == Expr::Kind::ArrayLiteral)
    {
        return std::ranges::all_of(e.m_Args,
                                   [](const E& arg)
                                   {
                                       return arg && IsPureConstantExpr(*arg);
                                   });
    }
    if (e.m_Kind == Expr::Kind::ArrayRepeat)
    {
        return (!e.m_Count || IsPureConstantExpr(*e.m_Count)) &&
               std::ranges::all_of(e.m_Args,
                                   [](const E& arg)
                                   {
                                       return arg && IsPureConstantExpr(*arg);
                                   });
    }
    return false;
}

inline auto FindInitFieldArg(const Expr& init, const Expr& member) -> std::optional<size_t>
{
    if (init.m_Kind != Expr::Kind::Initializer || init.m_UpdateBase)
    {
        return std::nullopt;
    }
    if (!init.m_FieldIndices.empty())
    {
        if (init.m_FieldIndices.size() != init.m_Args.size() || member.m_FieldIndices.empty())
        {
            return std::nullopt;
        }
        const size_t k_Target = member.m_FieldIndices[0];
        std::optional<size_t> match;
        for (size_t i = 0; i < init.m_FieldIndices.size(); ++i)
        {
            if (init.m_FieldIndices[i] == k_Target)
            {
                if (match)
                {
                    return std::nullopt;
                }
                match = i;
            }
        }
        return match;
    }
    if (!init.m_FieldNames.empty())
    {
        if (init.m_FieldNames.size() != init.m_Args.size())
        {
            return std::nullopt;
        }
        std::optional<size_t> match;
        for (size_t i = 0; i < init.m_FieldNames.size(); ++i)
        {
            if (init.m_FieldNames[i] == member.m_Text)
            {
                if (match)
                {
                    return std::nullopt;
                }
                match = i;
            }
        }
        return match;
    }
    if (!member.m_FieldIndices.empty() && member.m_FieldIndices[0] < init.m_Args.size())
    {
        return member.m_FieldIndices[0];
    }
    return std::nullopt;
}

} // namespace Agni
