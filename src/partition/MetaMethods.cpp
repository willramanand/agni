#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ConstEval.hpp"
#include "ir/DataLayout.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "partition/InstanceQueries.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/Span.hpp"

namespace Agni
{

void Instantiator::ResolveMetaMethodSig(const MetaScope& scope, std::vector<Type>& outParams, Type& outRet,
                                        std::shared_ptr<const InstanceCall>& outCall)
{
    const Function* m = scope.m_Method;
    const std::vector<Type>* ownerArgs =
        (scope.m_Structure && scope.m_Structure->m_InstanceOf && !scope.m_Structure->m_InstanceArgs.empty())
            ? &scope.m_Structure->m_InstanceArgs
            : nullptr;
    outParams.clear();
    outParams.reserve(m->m_Parameters.size());
    for (const auto& p : m->m_Parameters)
    {
        outParams.push_back(ownerArgs ? SubstituteIn(p.m_Type, m, ownerArgs, false) : p.m_Type);
    }
    outRet = ownerArgs ? SubstituteIn(m->m_Result, m, ownerArgs, false) : m->m_Result;
    if (!m->m_Generics.empty() && ownerArgs)
    {
        auto c = std::make_shared<InstanceCall>();
        c->m_Generic = m;
        c->m_Args = *ownerArgs;
        outCall = std::move(c);
    }
    else
    {
        outCall.reset();
    }
}

auto Instantiator::MakeFunctionPointer(const MetaScope& scope, const Type& fnPtrType,
                                       const std::shared_ptr<const InstanceCall>& call, Span span) -> E
{
    auto fnExpr = MakeExpr();
    fnExpr->m_Kind = Expr::Kind::Name;
    fnExpr->m_Span = span;
    fnExpr->m_Text = scope.m_MethodShortName;
    fnExpr->m_Type = fnPtrType;
    fnExpr->m_Symbol = -1;
    fnExpr->m_DynSlot = Expr::k_FnPointerSlot;
    if (call)
    {
        fnExpr->m_LinkName = InstanceLinkName(call->m_Generic->m_LinkName, call->m_Args);
        fnExpr->m_InstanceCall = call;
        QueueCallee(call, span);
    }
    else
    {
        fnExpr->m_LinkName = scope.m_Method->m_LinkName;
        NoteCallee(fnExpr->m_LinkName);
    }
    return fnExpr;
}

auto Instantiator::MethodCanBecomeFnPtr(const Function& fn, const Type& ret) const -> bool
{
    const bool k_HasPinningParam = std::ranges::any_of(fn.m_Parameters,
                                                       [](const Parameter& p)
                                                       {
                                                           return p.m_Pinning;
                                                       });
    const bool k_HasReplacesParam = std::ranges::find(fn.m_ReplacesParameters, true) != fn.m_ReplacesParameters.end();
    return !(fn.m_UnsafeFunction || fn.m_StoreInto || fn.m_BorrowSource || ret.ContainsBorrow() || fn.m_DynInterface ||
             fn.m_BoundInterface || !fn.m_DestructorTarget.empty() || fn.m_Test || fn.m_Bench || k_HasReplacesParam ||
             k_HasPinningParam);
}

auto Instantiator::RewriteMetaMethodCall(const Expr& e, const std::string& method, const MetaScope& scope) -> E
{
    const Function* m = scope.m_Method;
    const auto k_MakeBool = [&](bool val)
    {
        auto b = MakeExpr();
        b->m_Kind = Expr::Kind::Boolean;
        b->m_Span = e.m_Span;
        b->m_Text = val ? "true" : "false";
        b->m_Constant = Wide{val ? 1 : 0};
        b->m_Type = Type{"bool"};
        return b;
    };
    const auto k_MakeUsize = [&](uint64_t val)
    {
        auto u = MakeExpr();
        u->m_Kind = Expr::Kind::Integer;
        u->m_Literal = Expr::Literal::Number;
        u->m_Span = e.m_Span;
        u->m_Text = std::to_string(val);
        u->m_Constant = Wide{val};
        u->m_Type = Type{"usize"};
        return u;
    };
    if (method == "Method.name")
    {
        auto s = MakeExpr();
        s->m_Kind = Expr::Kind::Integer;
        s->m_Literal = Expr::Literal::Text;
        s->m_Span = e.m_Span;
        s->m_Text = scope.m_MethodShortName;
        s->m_Type = Substitute(e.m_Type);
        return s;
    }
    if (method == "Method.index")
    {
        return k_MakeUsize(scope.m_MethodIndex);
    }
    if (method == "Method.arity")
    {
        return k_MakeUsize(m->m_Parameters.size());
    }
    if (method == "Method.has_receiver")
    {
        return k_MakeBool(m->m_Receiver);
    }
    if (method == "Method.has")
    {
        const Type k_Ann = Substitute(e.m_InstanceCall->m_Args[1]);
        const bool k_Found = std::ranges::any_of(m->m_UserAnnotations,
                                                 [&](const UserAnnotation& ua)
                                                 {
                                                     return ua.m_ResolvedStruct == k_Ann.m_Name.Str();
                                                 });
        return k_MakeBool(k_Found);
    }
    if (method == "Method.annotation")
    {
        const Type k_Ann = Substitute(e.m_InstanceCall->m_Args[1]);
        const Type k_OptType = Substitute(e.m_Type);
        for (const auto& ua : m->m_UserAnnotations)
        {
            if (ua.m_ResolvedStruct == k_Ann.m_Name.Str() && ua.m_Evaluated)
            {
                auto p = MakeExpr();
                p->m_Kind = Expr::Kind::Present;
                p->m_Span = e.m_Span;
                p->m_Type = k_OptType;
                p->m_Args.push_back(CloneConstantExpr(*ua.m_Evaluated, e.m_Span));
                return p;
            }
        }
        auto n = MakeExpr();
        n->m_Kind = Expr::Kind::Null;
        n->m_Span = e.m_Span;
        n->m_Type = k_OptType;
        return n;
    }
    // Method.as_fn<F>(): F?
    const Type k_WantFn = Substitute(e.m_InstanceCall->m_Args[1]);
    const Type k_OptType = Substitute(e.m_Type);
    std::vector<Type> params;
    Type ret;
    std::shared_ptr<const InstanceCall> call;
    ResolveMetaMethodSig(scope, params, ret, call);
    const Type k_ActualFn = Type::FunctionPointer(std::move(params), ret);
    if (k_WantFn.m_Form == Type::Form::FnPointer && k_ActualFn == k_WantFn && MethodCanBecomeFnPtr(*m, ret))
    {
        auto p = MakeExpr();
        p->m_Kind = Expr::Kind::Present;
        p->m_Span = e.m_Span;
        p->m_Type = k_OptType;
        p->m_Args.push_back(MakeFunctionPointer(scope, k_ActualFn, call, e.m_Span));
        return p;
    }
    auto n = MakeExpr();
    n->m_Kind = Expr::Kind::Null;
    n->m_Span = e.m_Span;
    n->m_Type = k_OptType;
    return n;
}

void Instantiator::CheckDeferredAssert(const Expr& e)
{
    if (!k_WritableProgram)
    {
        RequestSerialBail();
        return;
    }
    const struct ConcreteGuard
    {
        bool& m_Flag;
        bool m_Saved;
        ~ConcreteGuard()
        {
            m_Flag = m_Saved;
        }
    } k_ConcreteGuard{m_ExpandingConcrete, m_ExpandingConcrete};
    m_ExpandingConcrete = true;
    const E k_Condition = Clone(*e.m_Args[0]);
    const ConstEval::Generics k_Hooks{
        [this](const Function& f, const std::vector<Type>& args, const Type& t)
        {
            return SubstituteTypeParams(MutableProgram(), f.m_Generics, args, t);
        },
        [this](const std::string& query, const Type& t) -> std::optional<Wide>
        {
            if (t.m_Name == "void" || (t.m_Form == Type::Form::Array && t.m_Length == Type::k_Unsized) ||
                !CanQueryStorageLayout(m_Program, t))
            {
                return std::nullopt;
            }
            const struct StorageLayout k_Lay = ComputeStorageLayout(m_Program, t);
            return Wide(query == "size_of" ? k_Lay.m_Size : k_Lay.m_Align);
        },
        &m_Program,
        m_CurrentUnit < m_Program.m_Units.size() ? m_Program.m_Units[m_CurrentUnit]->m_Module.m_Name : std::string{}};
    const auto k_Outcome = ConstEval::Expression(
        *k_Condition,
        [this](const Expr& call)
        {
            return ConstCalleeOf(m_Program, call, false);
        },
        &k_Hooks);
    std::string where = "in instance '";
    if (m_Generic)
    {
        where += m_Generic->m_Name;
        if (m_Arguments && !m_Arguments->empty())
        {
            where += '<';
            for (size_t i = 0; i < m_Arguments->size(); ++i)
            {
                where += (i ? ", " : "") + DisplayDiagnosticType(m_Program, (*m_Arguments)[i]);
            }
            where += '>';
        }
    }
    where += '\'';
    const std::string k_Message = e.m_Args[1] ? e.m_Args[1]->m_Text : std::string();
    if (!k_Outcome.m_Error.empty() || !k_Outcome.m_Value)
    {
        Fail(m_RootRequest.second, "E0835", where + ": static_assert condition is not a constant: " + k_Message,
             m_RootRequest.first);
        return;
    }
    if (*k_Outcome.m_Value == 0)
    {
        Fail(m_RootRequest.second, "E0835", where + ": static_assert failed: " + k_Message, m_RootRequest.first);
        return;
    }
}

} // namespace Agni
