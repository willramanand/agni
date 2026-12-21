#include <algorithm>
#include <cstddef>
#include <cstring>
#include <functional>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>

#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "partition/ReachWalk.hpp"
#include "partition/Reachability.hpp"
#include "typed_walk.hpp"

namespace Agni
{

using ReachInternal::CollectConcreteNominalsImpl;
using ReachInternal::ForEachDynConformanceMethod;
using typed_walk::walk_reach_stmt_impl;

auto TypeMentionsAnyParameter(const Type& t) -> bool
{
    return t.m_Form == Type::Form::Parameter || (t.m_Traits && t.m_Traits->m_Parametric) ||
           (t.m_Form == Type::Form::Array && t.m_LengthExpr != nullptr) ||
           (t.m_Element && TypeMentionsAnyParameter(*t.m_Element)) ||
           (t.m_Error && TypeMentionsAnyParameter(*t.m_Error)) ||
           (t.m_Params && std::ranges::any_of(*t.m_Params,
                                              [](const Type& p)
                                              {
                                                  return TypeMentionsAnyParameter(p);
                                              }));
}

void CollectConcreteNominals(const Type& t, const std::function<void(std::string_view)>& onName)
{
    CollectConcreteNominalsImpl(t, onName);
}

void WalkReachStmt(const Stmt& s, const std::function<void(const Expr&)>& onExpr,
                   const std::function<void(const Type&)>& onType)
{
    walk_reach_stmt_impl(s, onExpr, onType);
}

auto ExtractFunctionReach(const Program& program, const Function& f) -> SummaryFunctionReach
{
    SummaryFunctionReach out;
    out.m_LinkName = f.m_LinkName;
    std::set<std::string> callees;
    std::set<std::string, std::less<>> nominals;
    auto recordType = [&](const Type& rootType)
    {
        CollectConcreteNominalsImpl(rootType,
                                    [&](std::string_view name)
                                    {
                                        if (!nominals.contains(name))
                                        {
                                            nominals.emplace(name);
                                        }
                                    });
    };
    auto recordLink = [&](std::string_view link)
    {
        if (!link.empty())
        {
            callees.emplace(link);
        }
    };
    recordType(f.m_Result);
    for (const auto& p : f.m_Parameters)
    {
        recordType(p.m_Type);
    }
    if (f.m_AsyncOp)
    {
        recordType(f.m_AsyncOp->m_Type);
    }
    if (f.m_AsyncPoll)
    {
        recordLink(f.m_AsyncPoll->m_LinkName);
    }
    if (f.m_AsyncBody)
    {
        recordLink(f.m_AsyncBody->m_LinkName);
    }
    auto onExpr = [&](const Expr& e)
    {
        if (!e.m_LinkName.Empty() && e.m_Kind != Expr::Kind::Cast)
        {
            recordLink(e.m_LinkName);
        }
        if (e.m_Kind == Expr::Kind::Cast &&
            (e.m_DynInterface || e.m_Type.InterfaceReference() || e.m_Type.OwnedClosure()))
        {
            for (const auto& slot : e.m_FieldNames)
            {
                recordLink(slot);
            }
            ForEachDynConformanceMethod(program, e,
                                        [&](const Function* m)
                                        {
                                            recordLink(m->m_LinkName);
                                        });
        }
    };
    if (f.m_Body)
    {
        walk_reach_stmt_impl(*f.m_Body, onExpr, recordType);
    }
    out.m_Callees.assign(callees.begin(), callees.end());
    out.m_NominalTypes.assign(nominals.begin(), nominals.end());
    return out;
}

auto ReachabilityReplay::Outgoing(size_t unit, const Function& fn) const -> const SummaryFunctionReach*
{
    if (!m_Edges || unit >= m_Predictions.size())
    {
        return nullptr;
    }
    const auto& digest = m_Predictions[unit];
    std::string key(digest.size(), '\0');
    std::memcpy(key.data(), digest.data(), digest.size());
    const auto k_Found = m_Edges->m_Units.find(key);
    if (k_Found == m_Edges->m_Units.end())
    {
        return nullptr;
    }
    const auto k_Entry = k_Found->second.find(fn.m_LinkName);
    return k_Entry == k_Found->second.end() ? nullptr : &k_Entry->second;
}

auto ReachabilityReplay::FunctionCalls(const Function& fn) const -> std::span<const ReachabilityReplay::Call>
{
    if (m_ByFunction)
    {
        if (const auto k_Found = m_ByFunction->find(&fn); k_Found != m_ByFunction->end())
        {
            return k_Found->second;
        }
    }
    return {};
}

} // namespace Agni
