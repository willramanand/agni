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
auto MaxSymbolInStmt(const Stmt& s) -> int;
auto MaxSymbolInExpr(const Expr& e) -> int
{
    int m = e.m_Kind == Expr::Kind::Variant ? -1 : e.m_Symbol;
    for (const auto& a : e.m_Args)
    {
        if (a)
        {
            m = std::max(m, MaxSymbolInExpr(*a));
        }
    }
    for (const auto& arm : e.m_Arms)
    {
        for (const int k_Sym : arm->m_Symbols)
        {
            m = std::max(m, k_Sym);
        }
        if (arm->m_Guard)
        {
            m = std::max(m, MaxSymbolInExpr(*arm->m_Guard));
        }
        if (arm->m_Expr)
        {
            m = std::max(m, MaxSymbolInExpr(*arm->m_Expr));
        }
        if (arm->m_Body)
        {
            m = std::max(m, MaxSymbolInStmt(*arm->m_Body));
        }
    }
    return m;
}
auto MaxSymbolInStmt(const Stmt& s) -> int
{
    int m = s.m_Symbol;
    for (const E* e : {&s.m_Expr, &s.m_Condition, &s.m_Place})
    {
        if (*e)
        {
            m = std::max(m, MaxSymbolInExpr(**e));
        }
    }
    for (const auto& child : s.m_Statements)
    {
        if (child)
        {
            m = std::max(m, MaxSymbolInStmt(*child));
        }
    }
    for (const S* child : {&s.m_Body, &s.m_Otherwise, &s.m_Init, &s.m_Increment})
    {
        if (*child)
        {
            m = std::max(m, MaxSymbolInStmt(**child));
        }
    }
    if (s.m_Expr)
    {
        for (const auto& arm : s.m_Expr->m_Arms)
        {
            if (arm->m_Body)
            {
                m = std::max(m, MaxSymbolInStmt(*arm->m_Body));
            }
        }
    }
    return m;
}
} // namespace
auto MaxSymbolInFn(const Function& f) -> int
{
    int m = -1;
    for (const auto& p : f.m_Parameters)
    {
        m = std::max(m, p.m_Symbol);
    }
    if (f.m_Body)
    {
        m = std::max(m, MaxSymbolInStmt(*f.m_Body));
    }
    return m;
}
auto CanQueryStorageLayout(const Program& program, const Type& t, int depth) -> bool
{
    if (depth > 32 || IsConstArgument(t) || TypeMentionsAnyParameter(t))
    {
        return false;
    }
    if (t.Slice() || t.InterfaceReference() || t.OwnedClosure() || t.Reference() || t.m_Form == Type::Form::Owner ||
        t.Pointer() || t.FnPointer() || t.NullNiche() || t.m_Form == Type::Form::Interface)
    {
        return true;
    }
    if (t.m_Form == Type::Form::Array)
    {
        return t.m_Length == Type::k_Unsized || !t.m_Element || CanQueryStorageLayout(program, *t.m_Element, depth + 1);
    }
    if (t.m_Form == Type::Form::Optional)
    {
        return t.m_Element && CanQueryStorageLayout(program, *t.m_Element, depth + 1);
    }
    if (t.m_Form == Type::Form::Result)
    {
        return t.m_Element && t.m_Error && CanQueryStorageLayout(program, *t.m_Element, depth + 1) &&
               CanQueryStorageLayout(program, *t.m_Error, depth + 1);
    }
    if (t.m_Form == Type::Form::Parameter)
    {
        return false;
    }
    if (t.m_Name == "void" || t.Bits() > 0 || t.Simd())
    {
        return true;
    }
    return program.m_NominalLayouts && program.m_NominalLayouts->contains(t.m_Name);
}

} // namespace Agni
