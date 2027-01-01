#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/Hash.hpp"
#include "ir/DataLayout.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "partition/InstanceQueries.hpp"
#include "partition/VerdictContract.hpp"
#include "partition/VerdictFields.hpp"

namespace Agni
{

namespace VerdictInternal
{
namespace
{
struct LayoutVisitState
{
    std::unordered_set<std::string>& m_SeenComplete;
    std::unordered_set<std::string> m_Active;
    std::unordered_map<std::string, int> m_MinDepth;
};

auto HashLayoutAndCapsImpl(const Program& program, Hasher& h, const Type& t, LayoutVisitState& state, int depth) -> bool
{
    if (depth > 32)
    {
        VerdictField(h, "#depth");
        return false;
    }
    HashTypeStructural(h, t, depth);
    if (CanQueryStorageLayout(program, t, depth))
    {
        const struct StorageLayout k_Lay = ComputeStorageLayout(program, t);
        VerdictU64(h, k_Lay.m_Size);
        VerdictU64(h, k_Lay.m_Align);
    }
    bool nominalComplete = true;
    if (t.m_Form == Type::Form::Named && !t.m_Name.Empty())
    {
        const std::string k_Key = t.m_Name.Str();
        const bool k_AlreadyComplete = state.m_SeenComplete.contains(k_Key);
        const bool k_InCycle = state.m_Active.contains(k_Key);
        bool shouldExpand = !k_AlreadyComplete && !k_InCycle;
        if (shouldExpand)
        {
            const auto k_It = state.m_MinDepth.find(k_Key);
            if (k_It != state.m_MinDepth.end() && k_It->second <= depth)
            {
                shouldExpand = false;
                nominalComplete = false;
            }
        }
        if (shouldExpand)
        {
            state.m_MinDepth[k_Key] = depth;
            state.m_Active.insert(k_Key);
            if (program.m_NominalLayouts)
            {
                if (const auto k_Lit = program.m_NominalLayouts->find(t.m_Name);
                    k_Lit != program.m_NominalLayouts->end())
                {
                    VerdictU64(h, k_Lit->second.m_Size);
                    VerdictU64(h, k_Lit->second.m_Align);
                }
            }
            if (program.m_Structures)
            {
                if (const auto k_Sit = program.m_Structures->find(t.m_Name); k_Sit != program.m_Structures->end())
                {
                    const Structure& st = *k_Sit->second;
                    uint64_t sflags = 0;
                    sflags |= (st.m_CLayout ? 1ull : 0ull) << 0u;
                    sflags |= (st.m_CUnion ? 1ull : 0ull) << 1u;
                    sflags |= (st.m_RefStruct ? 1ull : 0ull) << 2u;
                    sflags |= (st.m_Linear ? 1ull : 0ull) << 3u;
                    sflags |= (st.m_Tuple ? 1ull : 0ull) << 4u;
                    sflags |= (st.m_Distinct ? 1ull : 0ull) << 5u;
                    sflags |= (st.m_CEnum ? 1ull : 0ull) << 6u;
                    sflags |= (st.m_COpaque ? 1ull : 0ull) << 7u;
                    sflags |= (st.m_ClosureMutable ? 1ull : 0ull) << 8u;
                    sflags |= (st.m_ClosureOnce ? 1ull : 0ull) << 9u;
                    sflags |= (st.m_UnsafeShare ? 1ull : 0ull) << 10u;
                    sflags |= (st.m_UnsafeTransfer ? 1ull : 0ull) << 11u;
                    sflags |= (st.m_UnsafeReloadSafe ? 1ull : 0ull) << 12u;
                    sflags |= (st.m_PromisedCopy ? 1ull : 0ull) << 13u;
                    sflags |= (st.m_PromisedPlain ? 1ull : 0ull) << 14u;
                    sflags |= (st.m_NotCopy ? 1ull : 0ull) << 15u;
                    VerdictU64(h, sflags);
                    VerdictU64(h, st.m_Fields.size());
                    for (const auto& field : st.m_Fields)
                    {
                        VerdictField(h, field.m_Name);
                        if (!HashLayoutAndCapsImpl(program, h, field.m_Type, state, depth + 1))
                        {
                            nominalComplete = false;
                        }
                    }
                    VerdictU64(h, st.m_AsyncSlots.size());
                    VerdictU64(h, st.m_AsyncStates);
                }
            }
            if (program.m_Enumerations)
            {
                if (const auto k_Eit = program.m_Enumerations->find(t.m_Name); k_Eit != program.m_Enumerations->end())
                {
                    const Enumeration& en = *k_Eit->second;
                    VerdictU64(h, en.m_Variants.size());
                    for (const auto& var : en.m_Variants)
                    {
                        VerdictField(h, var.m_Name);
                        VerdictU64(h, var.m_Fields.size());
                        for (const auto& field : var.m_Fields)
                        {
                            VerdictField(h, field.m_Name);
                            if (!HashLayoutAndCapsImpl(program, h, field.m_Type, state, depth + 1))
                            {
                                nominalComplete = false;
                            }
                        }
                    }
                }
            }
            state.m_Active.erase(k_Key);
            // Mark complete only when no nested expansion hit the depth cutoff;
            // m_MinDepth prevents O(2^depth) re-expansion of truncated DAG nodes
            // while still allowing strictly shallower visits to expand further.
            if (nominalComplete)
            {
                state.m_SeenComplete.insert(k_Key);
            }
        }
    }
    bool childrenComplete = true;
    if (t.m_Element && !HashLayoutAndCapsImpl(program, h, *t.m_Element, state, depth + 1))
    {
        childrenComplete = false;
    }
    if (t.m_Error && !HashLayoutAndCapsImpl(program, h, *t.m_Error, state, depth + 1))
    {
        childrenComplete = false;
    }
    if (t.m_Params)
    {
        for (const auto& p : *t.m_Params)
        {
            if (!HashLayoutAndCapsImpl(program, h, p, state, depth + 1))
            {
                childrenComplete = false;
            }
        }
    }
    return nominalComplete && childrenComplete;
}
} // namespace

void HashLayoutAndCaps(const Program& program, Hasher& h, const Type& t, std::unordered_set<std::string>& seenNominals,
                       int depth)
{
    LayoutVisitState state{seenNominals, {}, {}};
    (void)HashLayoutAndCapsImpl(program, h, t, state, depth);
}

void HashConformanceFor(const Program& program, const Interface& iface, const Type& target,
                        const std::unordered_map<std::string_view, size_t>& fnUnitMap, Hasher& h)
{
    VerdictField(h, iface.m_ModuleName);
    VerdictField(h, iface.m_Name);
    std::vector<std::string> candidateKeys;
    candidateKeys.push_back(target.m_Name.Str());
    if (program.m_Structures)
    {
        if (const auto k_Sit = program.m_Structures->find(target.m_Name);
            k_Sit != program.m_Structures->end() && k_Sit->second->m_InstanceOf)
        {
            candidateKeys.push_back(k_Sit->second->m_InstanceOf->m_Type.m_Name.Str());
        }
    }
    if (program.m_Enumerations)
    {
        if (const auto k_Eit = program.m_Enumerations->find(target.m_Name);
            k_Eit != program.m_Enumerations->end() && k_Eit->second->m_InstanceOf)
        {
            candidateKeys.push_back(k_Eit->second->m_InstanceOf->m_Type.m_Name.Str());
        }
    }
    std::sort(candidateKeys.begin(), candidateKeys.end());
    candidateKeys.erase(std::unique(candidateKeys.begin(), candidateKeys.end()), candidateKeys.end());

    for (const auto& ckey : candidateKeys)
    {
        const auto k_ConfIt = program.m_Conformances.find({&iface, ckey});
        VerdictU64(h, k_ConfIt != program.m_Conformances.end() ? 1u : 0u);
        if (const auto k_AtIt = program.m_AssociatedTypes.find({&iface, ckey});
            k_AtIt != program.m_AssociatedTypes.end())
        {
            VerdictU64(h, k_AtIt->second.size());
            for (const auto& [k_Aname, k_Atype] : k_AtIt->second)
            {
                VerdictField(h, k_Aname);
                HashTypeStructural(h, k_Atype);
            }
        }
        if (const auto k_AcIt = program.m_AssociatedConsts.find({&iface, ckey});
            k_AcIt != program.m_AssociatedConsts.end())
        {
            VerdictU64(h, k_AcIt->second.size());
            for (const auto& [k_Cname, k_Cptr] : k_AcIt->second)
            {
                VerdictField(h, k_Cname);
                if (k_Cptr)
                {
                    VerdictField(h, k_Cptr->m_LinkName);
                    if (k_Cptr->m_Expr)
                    {
                        HashWideConst(h, k_Cptr->m_Expr->m_Constant);
                    }
                }
            }
        }
        for (const auto& req : iface.m_Requirements)
        {
            const auto k_Lo = program.m_ConformanceMethods.lower_bound(
                std::tuple<const Interface*, std::string, std::string, std::string>{&iface, ckey, "", req.m_Name});
            for (auto it = k_Lo; it != program.m_ConformanceMethods.end() && std::get<0>(it->first) == &iface &&
                                 std::get<1>(it->first) == ckey;
                 ++it)
            {
                if (std::get<3>(it->first) != req.m_Name)
                {
                    continue;
                }
                VerdictField(h, std::get<2>(it->first));
                VerdictField(h, req.m_Name);
                if (const Function* mf = it->second.first)
                {
                    HashFnContract(h, *mf);
                    const auto k_UIt = fnUnitMap.find(mf->m_LinkName);
                    if (k_UIt != fnUnitMap.end())
                    {
                        HashFnSourceOrAst(program, k_UIt->second, *mf, h);
                    }
                }
            }
        }
    }
}
} // namespace VerdictInternal

} // namespace Agni
