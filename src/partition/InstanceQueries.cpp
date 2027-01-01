#include "partition/InstanceQueries.hpp"

#include <algorithm>
#include <string>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "partition/Reachability.hpp"
#include "platform/Environment.hpp"
#include "sema/InstanceTypes.hpp"

namespace Agni
{

// AGNI_INTERNAL_RECHECK_INSTANCES: default = on (L4.3 verdict-cache gated);
// "off"/"0" = disable recheck; "1"/"fault" = force recheck bypassing partition
// memo/noop ("fault" also breaks the first instance's substitution so tests see
// the recheck fire).
auto RecheckMode() -> const std::string&
{
    static const std::string k_Mode = []
    {
        auto value = TryEnvironmentValue("AGNI_INTERNAL_RECHECK_INSTANCES");
        if (!value || !*value)
        {
            return std::string();
        }
        return **value == "1" || **value == "fault" ? **value : std::string();
    }();
    return k_Mode;
}
auto RecheckDisabled() -> bool
{
    static const bool k_Disabled = []
    {
        auto value = TryEnvironmentValue("AGNI_INTERNAL_RECHECK_INSTANCES");
        return value && *value && (**value == "off" || **value == "0");
    }();
    return k_Disabled;
}

namespace
{
template <bool CountVisits>
auto MaxSymbolInStmtImpl(const Stmt& s, size_t* visits) -> int;

template <bool CountVisits>
auto MaxSymbolInExprImpl(const Expr& e, size_t* visits) -> int
{
    if constexpr (CountVisits)
    {
        ++*visits;
    }
    int m = e.m_Kind == Expr::Kind::Variant ? -1 : e.m_Symbol;
    for (const auto& a : e.m_Args)
    {
        if (a)
        {
            m = std::max(m, MaxSymbolInExprImpl<CountVisits>(*a, visits));
        }
    }
    if (e.m_UpdateBase)
    {
        m = std::max(m, MaxSymbolInExprImpl<CountVisits>(*e.m_UpdateBase, visits));
    }
    for (const auto& arm : e.m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        for (const int k_Sym : arm->m_Symbols)
        {
            m = std::max(m, k_Sym);
        }
        if (arm->m_Guard)
        {
            m = std::max(m, MaxSymbolInExprImpl<CountVisits>(*arm->m_Guard, visits));
        }
        if (arm->m_Expr)
        {
            m = std::max(m, MaxSymbolInExprImpl<CountVisits>(*arm->m_Expr, visits));
        }
        if (arm->m_Body)
        {
            m = std::max(m, MaxSymbolInStmtImpl<CountVisits>(*arm->m_Body, visits));
        }
    }
    return m;
}

template <bool CountVisits>
auto MaxSymbolInStmtImpl(const Stmt& s, size_t* visits) -> int
{
    if constexpr (CountVisits)
    {
        ++*visits;
    }
    int m = s.m_Symbol;
    for (const E* e : {&s.m_Expr, &s.m_Condition, &s.m_Place})
    {
        if (*e)
        {
            m = std::max(m, MaxSymbolInExprImpl<CountVisits>(**e, visits));
        }
    }
    for (const auto& child : s.m_Statements)
    {
        if (child)
        {
            m = std::max(m, MaxSymbolInStmtImpl<CountVisits>(*child, visits));
        }
    }
    for (const S* child : {&s.m_Body, &s.m_Otherwise, &s.m_Init, &s.m_Increment})
    {
        if (*child)
        {
            m = std::max(m, MaxSymbolInStmtImpl<CountVisits>(**child, visits));
        }
    }
    return m;
}
} // namespace
auto MaxSymbolInFn(const Function& fn) -> int
{
    int m = -1;
    for (const auto& p : fn.m_Parameters)
    {
        m = std::max(m, p.m_Symbol);
    }
    if (fn.m_Body)
    {
        m = std::max(m, MaxSymbolInStmtImpl<false>(*fn.m_Body, nullptr));
    }
    return m;
}
auto MaxSymbolInFnWithVisits(const Function& fn, size_t& visits) -> int
{
    visits = 0;
    int m = -1;
    for (const auto& p : fn.m_Parameters)
    {
        m = std::max(m, p.m_Symbol);
    }
    if (fn.m_Body)
    {
        m = std::max(m, MaxSymbolInStmtImpl<true>(*fn.m_Body, &visits));
    }
    return m;
}
auto CanQueryStorageLayout(const Program& program, const Type& type, int depth) -> bool
{
    if (depth > 32 || IsConstArgument(type) || TypeMentionsAnyParameter(type))
    {
        return false;
    }
    if (type.Slice() || type.InterfaceReference() || type.OwnedClosure() || type.Reference() ||
        type.m_Form == Type::Form::Owner || type.Pointer() || type.FnPointer() || type.NullNiche() ||
        type.m_Form == Type::Form::Interface)
    {
        return true;
    }
    if (type.m_Form == Type::Form::Array)
    {
        return type.m_Length == Type::k_Unsized || !type.m_Element ||
               CanQueryStorageLayout(program, *type.m_Element, depth + 1);
    }
    if (type.m_Form == Type::Form::Optional)
    {
        return type.m_Element && CanQueryStorageLayout(program, *type.m_Element, depth + 1);
    }
    if (type.m_Form == Type::Form::Result)
    {
        return type.m_Element && type.m_Error && CanQueryStorageLayout(program, *type.m_Element, depth + 1) &&
               CanQueryStorageLayout(program, *type.m_Error, depth + 1);
    }
    if (type.m_Form == Type::Form::Parameter)
    {
        return false;
    }
    if (type.m_Name == "void" || type.Bits() > 0 || type.Simd())
    {
        return true;
    }
    return program.m_NominalLayouts && program.m_NominalLayouts->contains(type.m_Name);
}

} // namespace Agni
