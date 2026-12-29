#include "sema/async/AsyncInternal.hpp"

#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

#include <algorithm>
#include <functional>
#include <set>
#include <string>
#include <vector>

namespace Agni::AsyncInternal
{

auto ExpressionAwaits(const Expr& e) -> bool;
auto StatementAwaits(const Stmt& st) -> bool
{
    for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place})
    {
        if (*e && ExpressionAwaits(**e))
        {
            return true;
        }
    }
    for (const auto& inner : st.m_Statements)
    {
        if (inner && StatementAwaits(*inner))
        {
            return true;
        }
    }
    for (const S* inner : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment})
    {
        if (*inner && StatementAwaits(**inner))
        {
            return true;
        }
    }
    return false;
}
auto ArmAwaits(const MatchArm& arm) -> bool
{
    return (arm.m_Guard && ExpressionAwaits(*arm.m_Guard)) || (arm.m_Expr && ExpressionAwaits(*arm.m_Expr)) ||
           (arm.m_Body && StatementAwaits(*arm.m_Body));
}

// L10.8 (D6.7): `defer await expr;` (plus `defer discard await expr;`) is the only
// await-bearing `defer` form; nested `await` inside its operand or multi-stmt `defer` blocks stay
// refused.
auto IsDeferAwait(const Stmt& st) -> bool
{
    if (st.m_Kind != Stmt::Kind::Defer || !st.m_Body)
    {
        return false;
    }
    const Stmt* inner = st.m_Body.Get();
    if ((inner->m_Kind != Stmt::Kind::Expression && inner->m_Kind != Stmt::Kind::Discard) || !inner->m_Expr ||
        inner->m_Expr->m_Kind != Expr::Kind::Await || inner->m_Expr->m_Args.empty() || !inner->m_Expr->m_Args[0])
    {
        return false;
    }
    return !ExpressionAwaits(*inner->m_Expr->m_Args[0]);
}
auto ExpressionAwaits(const Expr& e) -> bool
{
    if (e.m_Kind == Expr::Kind::Await)
    {
        return true;
    }
    for (const auto& a : e.m_Args)
    {
        if (a && ExpressionAwaits(*a))
        {
            return true;
        }
    }
    if (e.m_UpdateBase && ExpressionAwaits(*e.m_UpdateBase))
    {
        return true;
    }
    for (const auto& arm : e.m_Arms)
    {
        if (arm && ArmAwaits(*arm))
        {
            return true;
        }
    }
    return false;
}
// Whether evaluating `e` runs code with effects that lifting an `await` past it would reorder.
auto ExpressionCalls(const Expr& e) -> bool
{
    if (e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall || e.m_Kind == Expr::Kind::New)
    {
        return true;
    }
    for (const auto& a : e.m_Args)
    {
        if (a && ExpressionCalls(*a))
        {
            return true;
        }
    }
    if (e.m_UpdateBase && ExpressionCalls(*e.m_UpdateBase))
    {
        return true;
    }
    return !e.m_Arms.empty();
}
void EachSymbol(const Stmt& st, const std::function<void(int)>& visit);
void EachSymbol(const Expr& e, const std::function<void(int)>& visit)
{
    visit(e.m_Symbol);
    for (const auto& a : e.m_Args)
    {
        if (a)
        {
            EachSymbol(*a, visit);
        }
    }
    if (e.m_UpdateBase)
    {
        EachSymbol(*e.m_UpdateBase, visit);
    }
    for (const auto& arm : e.m_Arms)
    {
        for (const int k_S : arm->m_Symbols)
        {
            visit(k_S);
        }
        for (const E* x : {&arm->m_Guard, &arm->m_Expr})
        {
            if (*x)
            {
                EachSymbol(**x, visit);
            }
        }
        if (arm->m_Body)
        {
            EachSymbol(*arm->m_Body, visit);
        }
    }
}
void EachSymbol(const Stmt& st, const std::function<void(int)>& visit)
{
    visit(st.m_Symbol);
    for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place})
    {
        if (*e)
        {
            EachSymbol(**e, visit);
        }
    }
    for (const auto& inner : st.m_Statements)
    {
        if (inner)
        {
            EachSymbol(*inner, visit);
        }
    }
    for (const S* inner : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment})
    {
        if (*inner)
        {
            EachSymbol(**inner, visit);
        }
    }
}

namespace
{
auto NotAcrossAwaitReason(const Program& program, const Type& type, std::set<const Structure*>& seenStructs,
                          std::set<const Enumeration*>& seenEnums) -> std::string
{
    const auto k_HasAttr = [](const std::vector<BuiltinAnnotation>& annotations)
    {
        return std::ranges::any_of(annotations,
                                   [](const BuiltinAnnotation& a)
                                   {
                                       return a.m_Space == "task" && a.m_Name == "not_across_await";
                                   });
    };
    if (type.m_Form == Type::Form::Optional || type.m_Form == Type::Form::Array || type.m_Form == Type::Form::Owner)
    {
        return type.m_Element ? NotAcrossAwaitReason(program, *type.m_Element, seenStructs, seenEnums) : std::string{};
    }
    if (type.m_Form == Type::Form::Result)
    {
        if (type.m_Element)
        {
            if (auto r = NotAcrossAwaitReason(program, *type.m_Element, seenStructs, seenEnums); !r.empty())
            {
                return r;
            }
        }
        return type.m_Error ? NotAcrossAwaitReason(program, *type.m_Error, seenStructs, seenEnums) : std::string{};
    }
    if (type.m_Form == Type::Form::Tuple && type.m_Params)
    {
        for (const auto& elem : *type.m_Params)
        {
            if (auto r = NotAcrossAwaitReason(program, elem, seenStructs, seenEnums); !r.empty())
            {
                return r;
            }
        }
        return {};
    }
    if (type.m_Form != Type::Form::Named)
    {
        return {};
    }
    if (program.m_Structures)
    {
        if (const auto k_It = program.m_Structures->find(type.m_Name); k_It != program.m_Structures->end())
        {
            const Structure* s = k_It->second;
            if (k_HasAttr(s->m_Annotations) || (s->m_InstanceOf && k_HasAttr(s->m_InstanceOf->m_Annotations)))
            {
                return DisplayDiagnosticType(program, type);
            }
            if (seenStructs.insert(s).second)
            {
                const Function* afn =
                    s->m_AsyncFn ? s->m_AsyncFn : (s->m_InstanceOf ? s->m_InstanceOf->m_AsyncFn : nullptr);
                if (afn)
                {
                    for (const auto& p : afn->m_Parameters)
                    {
                        if (auto r = NotAcrossAwaitReason(program, p.m_Type, seenStructs, seenEnums); !r.empty())
                        {
                            return r;
                        }
                    }
                    for (const auto& arg : s->m_InstanceArgs)
                    {
                        if (auto r = NotAcrossAwaitReason(program, arg, seenStructs, seenEnums); !r.empty())
                        {
                            return r;
                        }
                    }
                }
                else
                {
                    for (const auto& field : s->m_Fields)
                    {
                        if (auto r = NotAcrossAwaitReason(program, field.m_Type, seenStructs, seenEnums); !r.empty())
                        {
                            return r;
                        }
                    }
                }
            }
            return {};
        }
    }
    if (program.m_Enumerations)
    {
        if (const auto k_It = program.m_Enumerations->find(type.m_Name); k_It != program.m_Enumerations->end())
        {
            const Enumeration* en = k_It->second;
            if (k_HasAttr(en->m_Annotations) || (en->m_InstanceOf && k_HasAttr(en->m_InstanceOf->m_Annotations)))
            {
                return DisplayDiagnosticType(program, type);
            }
            if (seenEnums.insert(en).second)
            {
                for (const auto& variant : en->m_Variants)
                {
                    for (const auto& field : variant.m_Fields)
                    {
                        if (auto r = NotAcrossAwaitReason(program, field.m_Type, seenStructs, seenEnums); !r.empty())
                        {
                            return r;
                        }
                    }
                }
            }
        }
    }
    return {};
}
} // namespace
auto NotAcrossAwaitType(const Program& program, const Type& type) -> std::string
{
    std::set<const Structure*> seenStructs;
    std::set<const Enumeration*> seenEnums;
    return NotAcrossAwaitReason(program, type, seenStructs, seenEnums);
}

auto FrameHoldsSelf(const Type& type, const Structure& target, std::set<const Structure*>& open, const Program& program)
    -> bool
{
    if (type.m_Form == Type::Form::Result)
    {
        return FrameHoldsSelf(*type.m_Element, target, open, program) ||
               FrameHoldsSelf(*type.m_Error, target, open, program);
    }
    if (type.m_Form == Type::Form::Optional || type.m_Form == Type::Form::Array)
    {
        return FrameHoldsSelf(*type.m_Element, target, open, program);
    }
    if (type.m_Form != Type::Form::Named)
    {
        return false;
    }
    const auto k_Found = program.m_Structures->find(type.m_Name);
    if (k_Found == program.m_Structures->end())
    {
        return false;
    }
    const auto* s = k_Found->second;
    if (s == &target)
    {
        return true;
    }
    if (!open.insert(s).second)
    {
        return false;
    }
    for (const auto& field : s->m_Fields)
    {
        if (FrameHoldsSelf(field.m_Type, target, open, program))
        {
            return true;
        }
    }
    return false;
}

} // namespace Agni::AsyncInternal
