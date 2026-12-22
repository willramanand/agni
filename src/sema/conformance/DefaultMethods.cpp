#include "sema/conformance/DefaultMethods.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LinkName.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/Bindings.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/StorePlan.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverKind.hpp"
#include "sema/Substitution.hpp"
#include "sema/types/Construction.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
auto SubstituteDefaultType(Program& program, const Function& tmpl, const Type& t,
                           const std::vector<std::optional<Type>>& bound,
                           const std::map<std::string, Type>& associatedTypes) -> Type
{
    if (t.m_Form == Type::Form::Parameter)
    {
        if (t.m_Name.StartsWith("Self."))
        {
            const auto k_Found = associatedTypes.find(t.m_Name.Str().substr(5));
            if (k_Found != associatedTypes.end())
            {
                return k_Found->second;
            }
        }
        return SubstituteGeneric(program, tmpl, t, bound);
    }
    if (!NeedsSubstitution(t))
    {
        return t;
    }
    if (t.m_Form == Type::Form::Named)
    {
        return SubstituteInstanceType(program, t,
                                      [&](const Type& arg)
                                      {
                                          return SubstituteDefaultType(program, tmpl, arg, bound, associatedTypes);
                                      });
    }
    if (t.SignatureLeaf())
    {
        return t.MapSignature(
            [&](const Type& p)
            {
                return SubstituteDefaultType(program, tmpl, p, bound, associatedTypes);
            });
    }
    if (t.m_Form == Type::Form::Tuple && t.m_Params)
    {
        std::vector<Type> elements;
        elements.reserve(t.m_Params->size());
        for (const auto& p : *t.m_Params)
        {
            elements.push_back(SubstituteDefaultType(program, tmpl, p, bound, associatedTypes));
        }
        return Type::Tuple(std::move(elements));
    }
    auto element = SubstituteDefaultType(program, tmpl, *t.m_Element, bound, associatedTypes);
    if (t.m_Form == Type::Form::Result)
    {
        return Type::Result(std::move(element),
                            SubstituteDefaultType(program, tmpl, *t.m_Error, bound, associatedTypes));
    }
    if (t.m_Form == Type::Form::Array)
    {
        return RebuildArrayType(std::move(element), t);
    }
    return Type::Compose(t.m_Form, std::move(element));
}

} // namespace
auto SynthesizeDefaultMethod(Program& program, std::vector<DefaultConformanceUse>& uses, Unit& unit,
                             const Interface& interface, const Function& r, const Type& target,
                             const std::string& targetSpelling, const std::string& linkName, Span conformanceSpan,
                             bool exposed, const std::vector<GenericParam>* ownerGenerics,
                             const std::vector<Type>& interfaceArgs, const std::map<std::string, Type>& associatedTypes,
                             std::optional<size_t> conformanceStatement) -> Function*
{
    const AstArenaScope k_ArenaScope(EnsureArena(unit.m_Module).get());
    Function* tmpl = r.m_DefaultTemplate;
    auto made = std::make_unique<Function>();
    made->m_Name = targetSpelling + '.' + r.m_Name;
    made->m_LinkName = linkName;
    made->m_Span = conformanceSpan;
    made->m_PublicSymbol = exposed;
    made->m_UnsafeFunction = r.m_UnsafeFunction;
    made->m_AsyncFunction = r.m_AsyncFunction;
    made->m_Receiver = !r.m_AssociatedSyntax && HasSelfParameter(r.m_Parameters);
    made->m_WrittenReceiverMode = r.m_WrittenReceiverMode;
    made->m_AssociatedSyntax = r.m_AssociatedSyntax;
    made->m_ExpressionBody = r.m_ExpressionBody;
    made->m_MethodType = target;
    made->m_ConformanceStatement = conformanceStatement;
    made->m_InlineHint = r.m_InlineHint.empty() ? "inline" : r.m_InlineHint;
    if (ownerGenerics && !ownerGenerics->empty())
    {
        made->m_Generics = *ownerGenerics;
        made->m_OwnerGenerics = ownerGenerics->size();
    }
    std::vector<Type> instanceArgs;
    instanceArgs.reserve(tmpl->m_Generics.size());
    instanceArgs.push_back(target);
    for (const auto& a : interfaceArgs)
    {
        instanceArgs.push_back(a);
    }
    const size_t k_MemberStart = 1 + interfaceArgs.size();
    const size_t k_MemberBegin = made->m_Generics.size();
    for (size_t gi = k_MemberStart; gi < tmpl->m_Generics.size(); ++gi)
    {
        GenericParam gp = tmpl->m_Generics[gi];
        gp.m_Type = ScopedParameter(unit, conformanceSpan, gp.m_Name);
        instanceArgs.push_back(gp.m_Type);
        made->m_Generics.push_back(std::move(gp));
    }
    std::vector<std::optional<Type>> bound;
    bound.reserve(instanceArgs.size());
    for (const auto& a : instanceArgs)
    {
        bound.emplace_back(a);
    }
    for (size_t mi = k_MemberBegin; mi < made->m_Generics.size(); ++mi)
    {
        auto& gp = made->m_Generics[mi];
        if (gp.m_FnSignature)
        {
            gp.m_FnSignature = gp.m_FnSignature->MapSignature(
                [&](const Type& p)
                {
                    return SubstituteDefaultType(program, *tmpl, p, bound, associatedTypes);
                });
        }
        for (auto& ia : gp.m_InterfaceArgs)
        {
            for (auto& arg : ia)
            {
                arg = SubstituteDefaultType(program, *tmpl, arg, bound, associatedTypes);
            }
        }
    }
    made->m_Parameters = tmpl->m_Parameters;
    for (size_t i = 0; i < made->m_Parameters.size(); ++i)
    {
        made->m_Parameters[i].m_Type =
            SubstituteDefaultType(program, *tmpl, tmpl->m_Parameters[i].m_Type, bound, associatedTypes);
        made->m_Parameters[i].m_Symbol = static_cast<int>(i);
    }
    made->m_Result = SubstituteDefaultType(program, *tmpl, tmpl->m_Result, bound, associatedTypes);
    made->m_NeverResult = tmpl->m_NeverResult;
    if (made->m_Result.m_Form == Type::Form::Result && !program.m_Enumerations->contains(made->m_Result.m_Name))
    {
        made->m_Result = ResolveResultShape(program, unit, made->m_Result, conformanceSpan);
    }
    made->m_BorrowFrom = tmpl->m_BorrowFrom;
    made->m_BorrowFromMore = tmpl->m_BorrowFromMore;
    made->m_BorrowFromFields = tmpl->m_BorrowFromFields;
    made->m_BorrowSource = tmpl->m_BorrowSource;
    made->m_BorrowSourcesMore = tmpl->m_BorrowSourcesMore;
    made->m_BorrowField = tmpl->m_BorrowField;
    made->m_BorrowCarried = tmpl->m_BorrowCarried;
    made->m_ReceiverViewWritten = tmpl->m_ReceiverViewWritten;
    made->m_ReceiverViewSpan = tmpl->m_ReceiverViewSpan;
    made->m_ReceiverViewEntries = tmpl->m_ReceiverViewEntries;
    made->m_ExportedReceiverView = tmpl->m_ExportedReceiverView;
    made->m_StoreInto = BuildStorePlan(program, *made);

    auto call = MakeExpr();
    call->m_Kind = Expr::Kind::Call;
    call->m_Span = conformanceSpan;
    call->m_Text = tmpl->m_Name;
    call->m_Type = r.m_AsyncFunction && tmpl->m_AsyncOp
                       ? InstantiateType(program, tmpl->m_AsyncOp, nullptr, instanceArgs, &unit, conformanceSpan)
                       : made->m_Result;
    auto ic = std::make_shared<InstanceCall>();
    ic->m_Generic = tmpl;
    ic->m_Args = instanceArgs;
    if (std::ranges::none_of(ic->m_Args, TypeMentionsParameter))
    {
        call->m_LinkName = InstanceLinkName(tmpl->m_LinkName, ic->m_Args);
    }
    call->m_InstanceCall = std::move(ic);
    for (size_t i = 0; i < made->m_Parameters.size(); ++i)
    {
        auto arg = MakeExpr();
        arg->m_Kind = Expr::Kind::Name;
        arg->m_Span = conformanceSpan;
        arg->m_Text = made->m_Parameters[i].m_Name;
        arg->m_Type = made->m_Parameters[i].m_Type;
        arg->m_Symbol = made->m_Parameters[i].m_Symbol;
        arg->m_IsPlace = true;
        if (!made->m_Parameters[i].m_Type.Reference())
        {
            auto mv = MakeExpr();
            mv->m_Kind = Expr::Kind::Move;
            mv->m_Span = conformanceSpan;
            mv->m_Text = "move";
            mv->m_Type = made->m_Parameters[i].m_Type;
            mv->m_Args.push_back(std::move(arg));
            call->m_Args.push_back(std::move(mv));
        }
        else
        {
            call->m_Args.push_back(std::move(arg));
        }
    }
    E bodyExpr = std::move(call);
    if (r.m_AsyncFunction)
    {
        auto awaited = MakeExpr();
        awaited->m_Kind = Expr::Kind::Await;
        awaited->m_Span = conformanceSpan;
        awaited->m_Type = made->m_Result;
        if (tmpl->m_AsyncPoll)
        {
            auto pollCall = std::make_shared<InstanceCall>();
            pollCall->m_Generic = tmpl->m_AsyncPoll;
            pollCall->m_Args = std::move(instanceArgs);
            if (!TypeMentionsParameter(target))
            {
                awaited->m_LinkName = InstanceLinkName(tmpl->m_AsyncPoll->m_LinkName, pollCall->m_Args);
            }
            awaited->m_InstanceCall = std::move(pollCall);
        }
        awaited->m_Args.push_back(std::move(bodyExpr));
        bodyExpr = std::move(awaited);
    }
    auto stmt = MakeStmt();
    stmt->m_Kind = made->m_Result.m_Name == "void" ? Stmt::Kind::Expression : Stmt::Kind::Return;
    stmt->m_Span = conformanceSpan;
    stmt->m_Expr = std::move(bodyExpr);
    auto blk = MakeStmt();
    blk->m_Kind = Stmt::Kind::Block;
    blk->m_Span = conformanceSpan;
    blk->m_Statements.push_back(std::move(stmt));
    made->m_Body = std::move(blk);

    Function* raw = made.get();
    unit.m_Module.m_SynthesizedMethods.push_back(std::move(made));
    uses.push_back({&unit, conformanceSpan, target, &interface, r.m_Name, tmpl, interfaceArgs, raw});
    return raw;
}

} // namespace Agni
