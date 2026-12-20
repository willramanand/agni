#include "model/StatementQueries.hpp"

#include <initializer_list>

#include "model/Ast.hpp"

namespace Agni
{

auto ContainsConstFor(const Stmt& st) -> bool
{
    if (st.m_Kind == Stmt::Kind::ConstFor)
    {
        return true;
    }
    for (const auto& s : st.m_Statements)
    {
        if (s && ContainsConstFor(*s))
        {
            return true;
        }
    }
    for (const Stmt* s : {st.m_Body.Get(), st.m_Otherwise.Get(), st.m_Init.Get(), st.m_Increment.Get()})
    {
        if (s && ContainsConstFor(*s))
        {
            return true;
        }
    }
    if (st.m_Expr)
    {
        for (const auto& arm : st.m_Expr->m_Arms)
        {
            if (arm->m_Body && ContainsConstFor(*arm->m_Body))
            {
                return true;
            }
        }
    }
    return false;
}

} // namespace Agni
