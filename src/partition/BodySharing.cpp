#include "partition/BodySharing.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ir/DataLayout.hpp"
#include "language/BuiltinRoles.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/StatementQueries.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/InstanceQueries.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "platform/Environment.hpp"

namespace Agni
{

namespace
{

auto IsIdentChar(char ch) -> bool
{
    const auto k_U = static_cast<unsigned char>(ch);
    return std::isalnum(k_U) != 0 || ch == '_';
}

auto IsIdentStart(char ch) -> bool
{
    const auto k_U = static_cast<unsigned char>(ch);
    return std::isalpha(k_U) != 0 || ch == '_';
}

void MarkAllUsed(std::vector<bool>& unused)
{
    std::ranges::fill(unused, false);
}

void MarkParamName(std::string_view name, const std::unordered_map<std::string_view, size_t>& nameToIdx,
                   std::vector<bool>& unused)
{
    if (name.empty())
    {
        return;
    }
    if (const auto k_It = nameToIdx.find(name); k_It != nameToIdx.end())
    {
        unused[k_It->second] = false;
        return;
    }
    const size_t k_Dot = name.find('.');
    const size_t k_Colon = name.find("::");
    const size_t k_Sep = std::min(k_Dot, k_Colon);
    if (k_Sep != std::string_view::npos)
    {
        if (const auto k_It = nameToIdx.find(name.substr(0, k_Sep)); k_It != nameToIdx.end())
        {
            unused[k_It->second] = false;
        }
    }
}

void MarkIdentifierTokens(std::string_view text, const std::unordered_map<std::string_view, size_t>& nameToIdx,
                          std::vector<bool>& unused)
{
    size_t i = 0;
    while (i < text.size())
    {
        if (!IsIdentStart(text[i]))
        {
            ++i;
            continue;
        }
        const size_t k_Start = i;
        ++i;
        while (i < text.size() && IsIdentChar(text[i]))
        {
            ++i;
        }
        const std::string_view k_Tok = text.substr(k_Start, i - k_Start);
        if (const auto k_It = nameToIdx.find(k_Tok); k_It != nameToIdx.end())
        {
            unused[k_It->second] = false;
        }
    }
}

auto IsReflectionLikeText(std::string_view text) -> bool
{
    if (text.empty())
    {
        return false;
    }
    if (text.find("meta::") != std::string_view::npos || text.find("reflect::") != std::string_view::npos ||
        text.find("meta.") != std::string_view::npos || text.find("reflect.") != std::string_view::npos ||
        text.find("type_name") != std::string_view::npos || text.find("type_id") != std::string_view::npos ||
        text.find("layout_id") != std::string_view::npos)
    {
        return true;
    }
    size_t i = 0;
    while (i < text.size())
    {
        if (!IsIdentStart(text[i]))
        {
            ++i;
            continue;
        }
        const size_t k_Start = i;
        ++i;
        while (i < text.size() && IsIdentChar(text[i]))
        {
            ++i;
        }
        const std::string_view k_Tok = text.substr(k_Start, i - k_Start);
        if (k_Tok == "size_of" || k_Tok == "align_of" || k_Tok == "offset_of" || k_Tok.starts_with("meta_") ||
            k_Tok.starts_with("reflect_"))
        {
            return true;
        }
    }
    return false;
}

struct UnusedParamScanner
{
    const std::unordered_map<std::string_view, size_t>& m_NameToIdx;
    std::vector<bool>& m_Unused;
    bool m_AllUsed = false;

    void MarkEverythingUsed()
    {
        m_AllUsed = true;
        MarkAllUsed(m_Unused);
    }

    void VisitType(const Type& t)
    {
        if (m_AllUsed)
        {
            return;
        }
        const std::string_view k_Name = t.m_Name.Str();
        if (t.m_Form == Type::Form::Parameter)
        {
            MarkParamName(k_Name, m_NameToIdx, m_Unused);
            MarkIdentifierTokens(k_Name, m_NameToIdx, m_Unused);
        }
        else
        {
            MarkParamName(k_Name, m_NameToIdx, m_Unused);
            const bool k_Parametric = t.m_Form == Type::Form::Tuple || (t.m_Traits && t.m_Traits->m_Parametric) ||
                                      k_Name.find('<') != std::string_view::npos ||
                                      k_Name.find('(') != std::string_view::npos ||
                                      k_Name.find("::") != std::string_view::npos;
            if (k_Parametric)
            {
                MarkIdentifierTokens(k_Name, m_NameToIdx, m_Unused);
            }
        }
        if (!t.m_LengthText.Empty())
        {
            MarkIdentifierTokens(t.m_LengthText.Str(), m_NameToIdx, m_Unused);
        }
        if (t.m_LengthExpr)
        {
            VisitExpr(*t.m_LengthExpr);
        }
        if (t.m_Element)
        {
            VisitType(*t.m_Element);
        }
        if (t.m_Error)
        {
            VisitType(*t.m_Error);
        }
        if (t.m_Params)
        {
            for (const auto& p : *t.m_Params)
            {
                VisitType(p);
            }
        }
        if (t.m_Args)
        {
            for (const auto& arg : *t.m_Args)
            {
                VisitType(arg.m_Type);
                if (arg.m_Value)
                {
                    VisitExpr(*arg.m_Value);
                }
            }
        }
    }

    void VisitMatchPattern(const MatchPattern& pat)
    {
        if (m_AllUsed)
        {
            return;
        }
        if (pat.m_StructType.HasValue())
        {
            VisitType(pat.m_StructType.Value());
        }
        for (const auto& entry : pat.m_Entries)
        {
            if (entry.m_Sub)
            {
                VisitMatchPattern(*entry.m_Sub);
            }
        }
        for (const auto& vp : pat.m_Values)
        {
            if (vp.m_Low)
            {
                VisitExpr(*vp.m_Low);
            }
            if (vp.m_High)
            {
                VisitExpr(*vp.m_High);
            }
        }
    }

    void VisitExpr(const Expr& e)
    {
        if (m_AllUsed)
        {
            return;
        }
        if (e.m_LayoutQuery || IsReflectionLikeText(e.m_Text) || IsReflectionLikeText(std::string_view(e.m_LinkName)))
        {
            MarkEverythingUsed();
            return;
        }
        VisitType(e.m_Type);
        if (e.m_CastType.Present())
        {
            VisitType(e.m_CastType.Get());
        }
        if (e.m_Kind == Expr::Kind::Name || e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall)
        {
            MarkParamName(e.m_Text, m_NameToIdx, m_Unused);
        }
        if (e.m_Count)
        {
            VisitExpr(*e.m_Count);
        }
        if (e.m_TypeArgs)
        {
            for (const auto& arg : *e.m_TypeArgs)
            {
                VisitType(arg.m_Type);
                if (arg.m_Value)
                {
                    VisitExpr(*arg.m_Value);
                }
            }
        }
        if (e.m_OwnerTypeArgs)
        {
            for (const auto& arg : *e.m_OwnerTypeArgs)
            {
                VisitType(arg.m_Type);
                if (arg.m_Value)
                {
                    VisitExpr(*arg.m_Value);
                }
            }
        }
        if (e.m_InstanceCall)
        {
            for (const auto& arg : e.m_InstanceCall->m_Args)
            {
                VisitType(arg);
            }
        }
        if (e.m_DynSlotCalls)
        {
            for (const auto& call : *e.m_DynSlotCalls)
            {
                if (call)
                {
                    for (const auto& arg : call->m_Args)
                    {
                        VisitType(arg);
                    }
                }
            }
        }
        if (e.m_BoundArguments)
        {
            for (const auto& arg : *e.m_BoundArguments)
            {
                VisitType(arg);
            }
        }
        for (const auto& arg : e.m_Args)
        {
            if (arg)
            {
                VisitExpr(*arg);
            }
        }
        if (e.m_UpdateBase)
        {
            VisitExpr(*e.m_UpdateBase);
        }
        for (const auto& arm : e.m_Arms)
        {
            if (!arm)
            {
                continue;
            }
            for (const auto& ty : arm->m_Types)
            {
                VisitType(ty);
            }
            for (const auto& [k_Path, k_DropTy] : arm->m_DropPaths)
            {
                (void)k_Path;
                VisitType(k_DropTy);
            }
            for (const auto& test : arm->m_FieldTests)
            {
                VisitType(test.m_Type);
            }
            if (arm->m_Pattern)
            {
                VisitMatchPattern(*arm->m_Pattern);
            }
            for (const auto& pp : arm->m_PayloadPatterns)
            {
                if (pp)
                {
                    VisitMatchPattern(*pp);
                }
            }
            for (const auto& alt : arm->m_Alternatives)
            {
                for (const auto& pp : alt.m_PayloadPatterns)
                {
                    if (pp)
                    {
                        VisitMatchPattern(*pp);
                    }
                }
            }
            for (const auto& vp : arm->m_Values)
            {
                if (vp.m_Low)
                {
                    VisitExpr(*vp.m_Low);
                }
                if (vp.m_High)
                {
                    VisitExpr(*vp.m_High);
                }
            }
            if (arm->m_Guard)
            {
                VisitExpr(*arm->m_Guard);
            }
            if (arm->m_Expr)
            {
                VisitExpr(*arm->m_Expr);
            }
            if (arm->m_Body)
            {
                VisitStmt(*arm->m_Body);
            }
        }
    }

    void VisitStmt(const Stmt& s)
    {
        if (m_AllUsed)
        {
            return;
        }
        if (s.m_Kind == Stmt::Kind::ConstFor || s.m_ConstFor != nullptr)
        {
            MarkEverythingUsed();
            return;
        }
        VisitType(s.m_Type);
        if (s.m_Annotation.HasValue())
        {
            VisitType(s.m_Annotation.Value());
        }
        if (s.m_Destructure)
        {
            VisitType(s.m_Destructure->m_Type);
        }
        if (s.m_Expr)
        {
            VisitExpr(*s.m_Expr);
        }
        if (s.m_Condition)
        {
            VisitExpr(*s.m_Condition);
        }
        if (s.m_Place)
        {
            VisitExpr(*s.m_Place);
        }
        for (const auto& child : s.m_Statements)
        {
            if (child)
            {
                VisitStmt(*child);
            }
        }
        if (s.m_Body)
        {
            VisitStmt(*s.m_Body);
        }
        if (s.m_Otherwise)
        {
            VisitStmt(*s.m_Otherwise);
        }
        if (s.m_Init)
        {
            VisitStmt(*s.m_Init);
        }
        if (s.m_Increment)
        {
            VisitStmt(*s.m_Increment);
        }
    }

    void VisitGenericParam(const GenericParam& gp)
    {
        if (m_AllUsed)
        {
            return;
        }
        if (gp.m_ConstType.HasValue())
        {
            VisitType(gp.m_ConstType.Value());
        }
        if (gp.m_DefaultType.HasValue())
        {
            VisitType(gp.m_DefaultType.Value());
        }
        if (gp.m_FnBound.HasValue())
        {
            VisitType(gp.m_FnBound.Value());
        }
        if (gp.m_FnSignature.HasValue())
        {
            VisitType(gp.m_FnSignature.Value());
        }
        for (const auto& bound : gp.m_Bounds)
        {
            MarkIdentifierTokens(bound, m_NameToIdx, m_Unused);
        }
        for (const auto& boundArgs : gp.m_BoundArgs)
        {
            if (boundArgs)
            {
                for (const auto& arg : *boundArgs)
                {
                    VisitType(arg.m_Type);
                    if (arg.m_Value)
                    {
                        VisitExpr(*arg.m_Value);
                    }
                }
            }
        }
        for (const auto& ifaceArgs : gp.m_InterfaceArgs)
        {
            for (const auto& ty : ifaceArgs)
            {
                VisitType(ty);
            }
        }
        for (const auto& rm : gp.m_ResultMembers)
        {
            if (rm.m_Wrapper.HasValue())
            {
                VisitType(rm.m_Wrapper.Value());
            }
        }
        for (const auto& proj : gp.m_Projections)
        {
            VisitGenericParam(proj);
        }
    }
};

void CollectAddressTakenInStmt(const Stmt& s, std::unordered_set<std::string>& out);

void CollectInstanceAddressTaken(const InstanceCall& call, std::unordered_set<std::string>& out)
{
    if (!call.m_Generic)
    {
        return;
    }
    if (!call.m_Generic->m_LinkName.empty())
    {
        out.insert(call.m_Generic->m_LinkName);
    }
    if (std::ranges::none_of(call.m_Args,
                             [](const Type& arg)
                             {
                                 return TypeMentionsAnyParameter(arg);
                             }))
    {
        out.insert(InstanceLinkName(call.m_Generic->m_LinkName, call.m_Args));
    }
}

void CollectAddressTakenInExpr(const Expr& e, std::unordered_set<std::string>& out)
{
    if (e.m_Kind == Expr::Kind::Name && e.m_DynSlot == Expr::k_FnPointerSlot)
    {
        if (!e.m_LinkName.Empty())
        {
            out.emplace(std::string_view(e.m_LinkName));
        }
        if (e.m_InstanceCall)
        {
            CollectInstanceAddressTaken(*e.m_InstanceCall, out);
        }
    }
    if (e.m_Kind == Expr::Kind::Cast && (e.m_DynInterface || e.m_Type.InterfaceReference() || e.m_Type.OwnedClosure()))
    {
        if (!e.m_LinkName.Empty())
        {
            out.emplace(std::string_view(e.m_LinkName));
        }
        for (const auto& slot : e.m_FieldNames)
        {
            if (!slot.empty())
            {
                out.insert(slot);
            }
        }
        if (e.m_DynSlotCalls)
        {
            for (const auto& call : *e.m_DynSlotCalls)
            {
                if (call)
                {
                    CollectInstanceAddressTaken(*call, out);
                }
            }
        }
    }
    if (e.m_Count)
    {
        CollectAddressTakenInExpr(*e.m_Count, out);
    }
    if (e.m_TypeArgs)
    {
        for (const auto& arg : *e.m_TypeArgs)
        {
            if (arg.m_Value)
            {
                CollectAddressTakenInExpr(*arg.m_Value, out);
            }
        }
    }
    if (e.m_OwnerTypeArgs)
    {
        for (const auto& arg : *e.m_OwnerTypeArgs)
        {
            if (arg.m_Value)
            {
                CollectAddressTakenInExpr(*arg.m_Value, out);
            }
        }
    }
    for (const auto& arg : e.m_Args)
    {
        if (arg)
        {
            CollectAddressTakenInExpr(*arg, out);
        }
    }
    if (e.m_UpdateBase)
    {
        CollectAddressTakenInExpr(*e.m_UpdateBase, out);
    }
    for (const auto& arm : e.m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        if (arm->m_Guard)
        {
            CollectAddressTakenInExpr(*arm->m_Guard, out);
        }
        if (arm->m_Expr)
        {
            CollectAddressTakenInExpr(*arm->m_Expr, out);
        }
        if (arm->m_Body)
        {
            CollectAddressTakenInStmt(*arm->m_Body, out);
        }
    }
}

void CollectAddressTakenInStmt(const Stmt& s, std::unordered_set<std::string>& out)
{
    for (const E* ep : {&s.m_Expr, &s.m_Condition, &s.m_Place})
    {
        if (*ep)
        {
            CollectAddressTakenInExpr(**ep, out);
        }
    }
    for (const auto& child : s.m_Statements)
    {
        if (child)
        {
            CollectAddressTakenInStmt(*child, out);
        }
    }
    for (const S* sp : {&s.m_Body, &s.m_Otherwise, &s.m_Init, &s.m_Increment})
    {
        if (*sp)
        {
            CollectAddressTakenInStmt(**sp, out);
        }
    }
}

auto FunctionObservesReflection(const Program& program, const Function& fn) -> bool
{
    const BuiltinFamily k_Family = program.BuiltinFamily(fn);
    if (program.ReflectRole(fn) != ReflectRole::None || k_Family == BuiltinFamily::Meta ||
        k_Family == BuiltinFamily::Reflect || fn.m_DefaultNeedsRecord || fn.m_DefaultNeedsEnum ||
        fn.m_DefaultBodyTemplate || fn.m_ForeignSymbol || fn.m_ForeignTable)
    {
        return true;
    }
    for (const auto& ann : fn.m_Annotations)
    {
        if (ann.m_Space == "reflect" || ann.m_Space == "meta")
        {
            return true;
        }
    }
    if (!fn.m_Body)
    {
        return false;
    }
    if (ContainsConstFor(*fn.m_Body))
    {
        return true;
    }
    bool found = false;
    std::function<void(const Expr&)> scanExpr;
    std::function<void(const Stmt&)> scanStmt = [&](const Stmt& s)
    {
        if (found)
        {
            return;
        }
        if (s.m_Kind == Stmt::Kind::ConstFor || s.m_ConstFor != nullptr)
        {
            found = true;
            return;
        }
        for (const E* ep : {&s.m_Expr, &s.m_Condition, &s.m_Place})
        {
            if (*ep)
            {
                scanExpr(**ep);
            }
        }
        for (const auto& child : s.m_Statements)
        {
            if (child)
            {
                scanStmt(*child);
            }
        }
        for (const S* sp : {&s.m_Body, &s.m_Otherwise, &s.m_Init, &s.m_Increment})
        {
            if (*sp)
            {
                scanStmt(**sp);
            }
        }
    };
    scanExpr = [&](const Expr& e)
    {
        if (found)
        {
            return;
        }
        if (e.m_LayoutQuery || IsReflectionLikeText(e.m_Text) || IsReflectionLikeText(std::string_view(e.m_LinkName)))
        {
            found = true;
            return;
        }
        if (e.m_InstanceCall && e.m_InstanceCall->m_Generic)
        {
            const Function& callee = *e.m_InstanceCall->m_Generic;
            const BuiltinFamily k_CalleeFamily = program.BuiltinFamily(callee);
            if (program.ReflectRole(callee) != ReflectRole::None || k_CalleeFamily == BuiltinFamily::Meta ||
                k_CalleeFamily == BuiltinFamily::Reflect || callee.m_ForeignSymbol || callee.m_ForeignTable ||
                callee.m_DefaultNeedsRecord || callee.m_DefaultNeedsEnum || IsReflectionLikeText(callee.m_LinkName))
            {
                found = true;
                return;
            }
        }
        if (e.m_DynSlotCalls)
        {
            for (const auto& call : *e.m_DynSlotCalls)
            {
                if (!call || !call->m_Generic)
                {
                    continue;
                }
                const Function& callee = *call->m_Generic;
                const BuiltinFamily k_CalleeFamily = program.BuiltinFamily(callee);
                if (program.ReflectRole(callee) != ReflectRole::None || k_CalleeFamily == BuiltinFamily::Meta ||
                    k_CalleeFamily == BuiltinFamily::Reflect || callee.m_ForeignSymbol || callee.m_ForeignTable ||
                    callee.m_DefaultNeedsRecord || callee.m_DefaultNeedsEnum || IsReflectionLikeText(callee.m_LinkName))
                {
                    found = true;
                    return;
                }
            }
        }
        for (const auto& arg : e.m_Args)
        {
            if (arg)
            {
                scanExpr(*arg);
            }
        }
        if (e.m_UpdateBase)
        {
            scanExpr(*e.m_UpdateBase);
        }
        for (const auto& arm : e.m_Arms)
        {
            if (!arm)
            {
                continue;
            }
            if (arm->m_Guard)
            {
                scanExpr(*arm->m_Guard);
            }
            if (arm->m_Expr)
            {
                scanExpr(*arm->m_Expr);
            }
            if (arm->m_Body)
            {
                scanStmt(*arm->m_Body);
            }
        }
    };
    scanStmt(*fn.m_Body);
    return found;
}

} // namespace

auto ResolveGenericBodySharingMode() -> GenericBodySharingMode
{
    const auto k_Raw = TryEnvironmentValue("AGNI_INTERNAL_GENERIC_BODY_SHARING");
    if (!k_Raw || !*k_Raw)
    {
        return GenericBodySharingMode::Off;
    }
    if (**k_Raw == "use")
    {
        return GenericBodySharingMode::Use;
    }
    if (**k_Raw == "observe")
    {
        return GenericBodySharingMode::Observe;
    }
    return GenericBodySharingMode::Off;
}

auto AnalyzeUnusedTypeParams(const Function& tmpl) -> std::vector<bool>
{
    const size_t k_Count = tmpl.m_Generics.size();
    if (k_Count == 0)
    {
        return {};
    }
    std::vector<bool> unused(k_Count, true);
    if (!tmpl.m_Body || tmpl.m_SummarySkipped || tmpl.m_FnSummarySkipped || tmpl.m_PartialBody || tmpl.m_Poisoned ||
        tmpl.m_Builtin || tmpl.m_DefaultBodyTemplate || tmpl.m_AsyncFunction || tmpl.m_AsyncOp || tmpl.m_AsyncPoll ||
        tmpl.m_AsyncBody)
    {
        MarkAllUsed(unused);
        return unused;
    }

    std::unordered_map<std::string_view, size_t> nameToIdx;
    nameToIdx.reserve(k_Count);
    for (size_t i = 0; i < k_Count; ++i)
    {
        const auto& gp = tmpl.m_Generics[i];
        if (!gp.m_Name.empty())
        {
            nameToIdx.emplace(gp.m_Name, i);
        }
        if (gp.m_ConstType.HasValue() || gp.m_Linear || gp.m_Ref || gp.m_RecordBound || gp.m_EnumBound ||
            gp.m_RequiresValue != nullptr || !gp.m_ResultMembers.empty() || gp.m_RequiresResultFree ||
            gp.m_RequiresSharedBorrows)
        {
            unused[i] = false;
        }
    }

    UnusedParamScanner scanner{nameToIdx, unused, false};
    scanner.VisitType(tmpl.m_Result);
    for (const auto& param : tmpl.m_Parameters)
    {
        scanner.VisitType(param.m_Type);
        if (param.m_DefaultExpr)
        {
            scanner.VisitExpr(*param.m_DefaultExpr);
        }
    }
    if (tmpl.m_MethodType.HasValue())
    {
        scanner.VisitType(tmpl.m_MethodType.Value());
    }
    if (tmpl.m_ReceiverPath.HasValue())
    {
        scanner.VisitType(tmpl.m_ReceiverPath.Value());
    }
    if (tmpl.m_ConformanceQualifier.HasValue())
    {
        scanner.VisitType(tmpl.m_ConformanceQualifier.Value());
    }
    if (tmpl.m_BoundArguments)
    {
        for (const auto& arg : *tmpl.m_BoundArguments)
        {
            scanner.VisitType(arg);
        }
    }
    for (const auto& gp : tmpl.m_Generics)
    {
        scanner.VisitGenericParam(gp);
    }
    for (const auto& gp : tmpl.m_OwnerBounds)
    {
        scanner.VisitGenericParam(gp);
    }
    scanner.VisitStmt(*tmpl.m_Body);
    return unused;
}

auto ComputeSharedBodyKey(const Program& program, const Function& tmpl, const std::vector<Type>& args,
                          const BodySharingContext& ctx) -> std::optional<std::string>
{
    if (ctx.m_DebugLevel != "none" || ctx.m_AddressTaken || ctx.m_ReflectionObserved || ctx.m_Exported ||
        tmpl.m_CAbi != Function::CAbi::None || tmpl.m_AsyncFunction || tmpl.m_UnsafeFunction || tmpl.m_PublicSymbol ||
        tmpl.m_SummarySkipped || tmpl.m_FnSummarySkipped || tmpl.m_PartialBody || tmpl.m_Poisoned || tmpl.m_Builtin ||
        tmpl.m_ForeignSymbol || tmpl.m_ForeignTable || tmpl.m_DefaultNeedsRecord || tmpl.m_DefaultNeedsEnum ||
        tmpl.m_DefaultBodyTemplate || !tmpl.m_Body || tmpl.m_Generics.empty() || args.size() != tmpl.m_Generics.size())
    {
        return std::nullopt;
    }
    if (ContainsConstFor(*tmpl.m_Body) || FunctionObservesReflection(program, tmpl))
    {
        return std::nullopt;
    }

    const std::vector<bool> k_Unused = AnalyzeUnusedTypeParams(tmpl);
    bool anyUnused = false;
    for (const bool k_IsUnused : k_Unused)
    {
        if (k_IsUnused)
        {
            anyUnused = true;
            break;
        }
    }
    if (!anyUnused)
    {
        return std::nullopt;
    }

    std::string key = "agni-shared-body-1|";
    key += tmpl.m_LinkName;
    key += "|abi=" + std::to_string(static_cast<int>(tmpl.m_Abi));
    key += "|tf=";
    for (size_t i = 0; i < tmpl.m_TargetFeatures.size(); ++i)
    {
        if (i > 0)
        {
            key += ',';
        }
        key += tmpl.m_TargetFeatures[i];
    }
    key += "|args=[";
    for (size_t i = 0; i < args.size(); ++i)
    {
        if (i > 0)
        {
            key += ',';
        }
        if (k_Unused[i])
        {
            key += '_';
            continue;
        }
        if (TypeMentionsAnyParameter(args[i]))
        {
            return std::nullopt;
        }
        const std::string_view k_TypeName = args[i].m_Name.Str();
        key += std::to_string(k_TypeName.size());
        key += ':';
        key += k_TypeName;
        if (CanQueryStorageLayout(program, args[i]))
        {
            const StorageLayout k_Lay = ComputeStorageLayout(program, args[i]);
            key += "@s=" + std::to_string(k_Lay.m_Size) + ":a=" + std::to_string(k_Lay.m_Align);
        }
        else
        {
            key += "@s=?:a=?";
        }
        const Caps k_Caps = args[i].Caps();
        key += ":c=";
        key += k_Caps.m_Copyable ? '1' : '0';
        key += ":d=";
        key += k_Caps.m_Cleanup ? '1' : '0';
        key += ":l=";
        key += k_Caps.m_Linear ? '1' : '0';
        key += ":r=";
        key += k_Caps.m_Results ? '1' : '0';
    }
    key += ']';
    return key;
}

auto AnalyzePartitionBodySharing(const Program& program, const Partition& partition,
                                 std::span<const Function* const> templates, std::span<const std::vector<Type>> argsOf,
                                 std::string_view debugLevel) -> BodySharingSummary
{
    BodySharingSummary summary;
    if (ResolveGenericBodySharingMode() == GenericBodySharingMode::Off)
    {
        return summary;
    }

    std::unordered_set<std::string> addressTaken;
    const auto k_ScanFunction = [&](const Function& fn)
    {
        if (fn.m_Body)
        {
            CollectAddressTakenInStmt(*fn.m_Body, addressTaken);
        }
        for (const auto& param : fn.m_Parameters)
        {
            if (param.m_DefaultExpr)
            {
                CollectAddressTakenInExpr(*param.m_DefaultExpr, addressTaken);
            }
        }
    };
    for (const auto& unit : program.m_Units)
    {
        if (!unit)
        {
            continue;
        }
        for (const auto& fn : unit->m_Module.m_Functions)
        {
            k_ScanFunction(fn);
        }
        for (const auto& fp : unit->m_Module.m_SynthesizedMethods)
        {
            if (fp)
            {
                k_ScanFunction(*fp);
            }
        }
        for (const auto& g : unit->m_Module.m_Globals)
        {
            if (g.m_Initializer)
            {
                CollectAddressTakenInExpr(*g.m_Initializer, addressTaken);
            }
        }
        for (const auto& c : unit->m_Module.m_Constants)
        {
            if (c.m_Expr)
            {
                CollectAddressTakenInExpr(*c.m_Expr, addressTaken);
            }
        }
    }
    for (const auto& inst : partition.m_Instances)
    {
        if (inst)
        {
            k_ScanFunction(*inst);
        }
    }

    std::unordered_map<const Function*, bool> seenTemplates;
    std::unordered_map<const Function*, bool> reflectionCache;
    std::unordered_set<std::string> seenKeys;

    const size_t k_Count = std::min({partition.m_Instances.size(), templates.size(), argsOf.size()});
    for (size_t i = 0; i < k_Count; ++i)
    {
        const Function* inst = partition.m_Instances[i].get();
        const Function* tmpl = templates[i];
        if (!inst || !tmpl)
        {
            continue;
        }
        if (seenTemplates.emplace(tmpl, true).second)
        {
            ++summary.m_TemplatesAnalyzed;
            const auto k_Unused = AnalyzeUnusedTypeParams(*tmpl);
            if (std::ranges::any_of(k_Unused,
                                    [](bool isUnused)
                                    {
                                        return isUnused;
                                    }))
            {
                ++summary.m_TemplatesWithUnusedParams;
            }
        }

        auto [refIt, inserted] = reflectionCache.emplace(tmpl, false);
        if (inserted)
        {
            refIt->second = FunctionObservesReflection(program, *tmpl);
        }

        BodySharingContext ctx;
        ctx.m_DebugLevel = std::string(debugLevel);
        ctx.m_AddressTaken = addressTaken.contains(inst->m_LinkName) || addressTaken.contains(tmpl->m_LinkName);
        ctx.m_ReflectionObserved = refIt->second;
        ctx.m_Exported =
            partition.m_Exported.contains(inst) || inst->m_PublicSymbol || inst->m_CAbi == Function::CAbi::Export;

        auto key = ComputeSharedBodyKey(program, *tmpl, argsOf[i], ctx);
        if (!key || summary.m_SharedKeys.contains(inst->m_LinkName))
        {
            continue;
        }
        ++summary.m_InstancesEligible;
        if (!seenKeys.insert(*key).second)
        {
            ++summary.m_InstancesShareable;
        }
        summary.m_SharedKeys.emplace(inst->m_LinkName, std::move(*key));
    }

    return summary;
}

} // namespace Agni
