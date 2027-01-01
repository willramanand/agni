#include "sema/generics/VerdictBypass.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/BodyChecks.hpp"
#include "model/BodySummaries.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/Unit.hpp"
#include "sema/generics/Bindings.hpp"
#include "sema/generics/Parameters.hpp"

namespace Agni
{

namespace
{
auto BuildFunctionUnitMap(const Program& program) -> std::unordered_map<const Function*, size_t>
{
    std::unordered_map<const Function*, size_t> map;
    for (size_t u = 0; u < program.m_Units.size(); ++u)
    {
        if (!program.m_Units[u])
        {
            continue;
        }
        for (const auto& f : program.m_Units[u]->m_Module.m_Functions)
        {
            map.emplace(&f, u);
        }
        for (const auto& fp : program.m_Units[u]->m_Module.m_SynthesizedMethods)
        {
            if (fp)
            {
                map.emplace(fp.get(), u);
            }
        }
    }
    return map;
}

} // namespace
VerdictBypassContext::VerdictBypassContext(Program& owner) : m_Program(owner)
{
    if (m_Program.m_VerifiedInstanceVerdicts.empty())
    {
        return;
    }
    m_FunctionUnits = BuildFunctionUnitMap(m_Program);
    for (size_t u = 0; u < m_Program.m_Units.size(); ++u)
    {
        if (!m_Program.m_Units[u])
        {
            continue;
        }
        const auto& mod = m_Program.m_Units[u]->m_Module;
        m_ModuleUnits.emplace(&mod, u);
        for (const auto& s : mod.m_Structures)
        {
            if (!s.m_Type.m_Name.Empty())
            {
                m_NominalUnits.emplace(s.m_Type.m_Name.Str(), u);
            }
        }
        for (const auto& e : mod.m_Enumerations)
        {
            if (!e.m_Type.m_Name.Empty())
            {
                m_NominalUnits.emplace(e.m_Type.m_Name.Str(), u);
            }
        }
        for (const auto& iface : mod.m_Interfaces)
        {
            m_InterfaceUnits.emplace(&iface, u);
        }
    }
    const auto k_AddImplementation = [&](const std::string& targetName, size_t u)
    {
        if (targetName.empty() || u >= m_Program.m_Units.size())
        {
            return;
        }
        auto& list = m_ImplementationUnits[targetName];
        if (std::ranges::find(list, u) == list.end())
        {
            list.push_back(u);
        }
    };
    for (const auto& [k_Key, k_Mod] : m_Program.m_ConformanceHomes)
    {
        if (const auto k_Mit = m_ModuleUnits.find(k_Mod); k_Mit != m_ModuleUnits.end())
        {
            k_AddImplementation(std::get<1>(k_Key), k_Mit->second);
        }
    }
    for (const auto& [k_Key, k_Entry] : m_Program.m_ConformanceMethods)
    {
        if (const auto k_Mit = m_ModuleUnits.find(k_Entry.second); k_Mit != m_ModuleUnits.end())
        {
            k_AddImplementation(std::get<1>(k_Key), k_Mit->second);
        }
    }
    if (!m_Program.m_AssociatedConsts.empty())
    {
        std::unordered_map<const Constant*, size_t> constUnits;
        for (size_t u = 0; u < m_Program.m_Units.size(); ++u)
        {
            if (!m_Program.m_Units[u])
            {
                continue;
            }
            for (const auto& c : m_Program.m_Units[u]->m_Module.m_Constants)
            {
                constUnits.emplace(&c, u);
            }
        }
        for (const auto& [k_Key, k_Table] : m_Program.m_AssociatedConsts)
        {
            const std::string& targetName = std::get<1>(k_Key);
            for (const auto& [k_Name, k_Const] : k_Table)
            {
                (void)k_Name;
                if (!k_Const)
                {
                    continue;
                }
                if (const auto k_Cit = constUnits.find(k_Const); k_Cit != constUnits.end())
                {
                    k_AddImplementation(targetName, k_Cit->second);
                }
                else if (!targetName.empty())
                {
                    auto& list = m_ImplementationUnits[targetName];
                    if (std::ranges::find(list, SIZE_MAX) == list.end())
                    {
                        list.push_back(SIZE_MAX);
                    }
                }
            }
        }
    }
    for (size_t u = 0; u < m_Program.m_Units.size(); ++u)
    {
        if (!m_Program.m_Units[u])
        {
            continue;
        }
        for (const auto& sr : m_Program.m_Units[u]->m_Module.m_StatementRecords)
        {
            if (sr.m_ResolvedTarget && !sr.m_ResolvedTarget->m_Name.Empty())
            {
                k_AddImplementation(sr.m_ResolvedTarget->m_Name.Str(), u);
            }
            else if (!sr.m_Target.m_Name.Empty())
            {
                k_AddImplementation(sr.m_Target.m_Name.Str(), u);
            }
        }
    }
}

auto VerdictBypassContext::UnitUnchanged(size_t unit) const -> bool
{
    if (unit >= m_Program.m_Units.size() || !m_Program.m_Units[unit])
    {
        return false;
    }
    if (!m_Program.m_BodySummaries || !m_Program.m_BodySummaries->Skips(unit) ||
        unit >= m_Program.m_BodySummaries->m_Predict.size() || unit >= m_Program.m_BodySummaries->m_Used.size() ||
        !m_Program.m_BodySummaries->m_Used[unit])
    {
        return false;
    }
    const auto& currentPredict = m_Program.m_BodySummaries->m_Predict[unit];
    if (currentPredict == Digest{})
    {
        return false;
    }
    // Only treat the unit unchanged for generic verdicts when its full upstream
    // surface prediction matches (`by_predict`), never on a partial `by_source`
    // facet cutoff.
    if (!DigestEqual(m_Program.m_BodySummaries->m_Used[unit]->m_Predict, currentPredict))
    {
        return false;
    }
    // Bind verdict reuse to the exact unit prediction validated when `.iver`
    // was written (prevents U-021 stale-verdict reuse across intervening builds
    // that advance body summaries without replacing `.iver`).
    const auto k_PredIt = m_Program.m_VerifiedInstanceUnitPredictions.find(VerdictUnitKey(*m_Program.m_Units[unit]));
    return k_PredIt != m_Program.m_VerifiedInstanceUnitPredictions.end() &&
           DigestEqual(k_PredIt->second, currentPredict);
}

auto VerdictBypassContext::NominalOwnerUnit(const Type& t, const Structure*& outStructure,
                                            const Enumeration*& outEnumeration) const -> size_t
{
    outStructure = nullptr;
    outEnumeration = nullptr;
    if (m_Program.m_Structures)
    {
        if (const auto k_Sit = m_Program.m_Structures->find(t.m_Name.Str());
            k_Sit != m_Program.m_Structures->end() && k_Sit->second)
        {
            outStructure = k_Sit->second->m_InstanceOf ? k_Sit->second->m_InstanceOf : k_Sit->second;
        }
    }
    if (m_Program.m_Enumerations)
    {
        if (const auto k_Eit = m_Program.m_Enumerations->find(t.m_Name.Str());
            k_Eit != m_Program.m_Enumerations->end() && k_Eit->second)
        {
            outEnumeration = k_Eit->second->m_InstanceOf ? k_Eit->second->m_InstanceOf : k_Eit->second;
        }
    }
    if (const auto k_Nit = m_NominalUnits.find(t.m_Name.Str()); k_Nit != m_NominalUnits.end())
    {
        return k_Nit->second;
    }
    if (outStructure)
    {
        if (!outStructure->m_Type.m_Name.Empty())
        {
            if (const auto k_Nit = m_NominalUnits.find(outStructure->m_Type.m_Name.Str());
                k_Nit != m_NominalUnits.end())
            {
                return k_Nit->second;
            }
        }
        if (outStructure->m_GenericUnit)
        {
            for (size_t u = 0; u < m_Program.m_Units.size(); ++u)
            {
                if (m_Program.m_Units[u].get() == outStructure->m_GenericUnit)
                {
                    return u;
                }
            }
        }
    }
    if (outEnumeration)
    {
        if (!outEnumeration->m_Type.m_Name.Empty())
        {
            if (const auto k_Nit = m_NominalUnits.find(outEnumeration->m_Type.m_Name.Str());
                k_Nit != m_NominalUnits.end())
            {
                return k_Nit->second;
            }
        }
        if (outEnumeration->m_GenericUnit)
        {
            for (size_t u = 0; u < m_Program.m_Units.size(); ++u)
            {
                if (m_Program.m_Units[u].get() == outEnumeration->m_GenericUnit)
                {
                    return u;
                }
            }
        }
    }
    return SIZE_MAX;
}

auto VerdictBypassContext::ImplUnitsUnchanged(std::string_view name) const -> bool
{
    const auto k_It = m_ImplementationUnits.find(std::string(name));
    if (k_It == m_ImplementationUnits.end())
    {
        return true;
    }
    return std::ranges::all_of(k_It->second,
                               [&](size_t u)
                               {
                                   return UnitUnchanged(u);
                               });
}

auto VerdictBypassContext::TypeUnchanged(const Type& t, std::unordered_set<std::string>& visitedNominals) const -> bool
{
    if (TypeMentionsParameter(t))
    {
        return false;
    }
    if (t.m_Form == Type::Form::Named)
    {
        const Structure* st = nullptr;
        const Enumeration* en = nullptr;
        const size_t k_Owner = NominalOwnerUnit(t, st, en);
        if (k_Owner == SIZE_MAX || !UnitUnchanged(k_Owner) || !ImplUnitsUnchanged(t.m_Name.Str()))
        {
            return false;
        }
        if (st && !st->m_Type.m_Name.Empty() && !ImplUnitsUnchanged(st->m_Type.m_Name.Str()))
        {
            return false;
        }
        if (en && !en->m_Type.m_Name.Empty() && !ImplUnitsUnchanged(en->m_Type.m_Name.Str()))
        {
            return false;
        }
        if (visitedNominals.insert(t.m_Name.Str()).second)
        {
            if (st)
            {
                for (const auto& fld : st->m_Fields)
                {
                    if (!TypeUnchanged(fld.m_Type, visitedNominals))
                    {
                        return false;
                    }
                }
            }
            if (en)
            {
                for (const auto& var : en->m_Variants)
                {
                    for (const auto& fld : var.m_Fields)
                    {
                        if (!TypeUnchanged(fld.m_Type, visitedNominals))
                        {
                            return false;
                        }
                    }
                }
            }
        }
    }
    if (t.m_Form == Type::Form::Optional && !ImplUnitsUnchanged("Option"))
    {
        return false;
    }
    if (t.m_Form == Type::Form::Result && !ImplUnitsUnchanged("Result"))
    {
        return false;
    }
    if (t.Slice() && t.m_Form == Type::Form::SharedReference && !ImplUnitsUnchanged("Slice"))
    {
        return false;
    }
    if (t.m_Element && !TypeUnchanged(*t.m_Element, visitedNominals))
    {
        return false;
    }
    if (t.m_Error && !TypeUnchanged(*t.m_Error, visitedNominals))
    {
        return false;
    }
    if (t.m_Args)
    {
        for (const auto& a : *t.m_Args)
        {
            if (!TypeUnchanged(a.m_Type, visitedNominals))
            {
                return false;
            }
        }
    }
    if (t.m_Params)
    {
        for (const auto& p : *t.m_Params)
        {
            if (!TypeUnchanged(p, visitedNominals))
            {
                return false;
            }
        }
    }
    return true;
}

auto VerdictBypassContext::CachedPass(const Function& rootFunction, const std::vector<Type>& rootArgs,
                                      const GenericCallEdges& edgesByFunction) const -> bool
{
    if (m_Program.m_VerifiedInstanceVerdicts.empty() || rootFunction.m_LinkName.empty())
    {
        return false;
    }
    std::string id = rootFunction.m_LinkName + "(";
    for (size_t i = 0; i < rootArgs.size(); ++i)
    {
        if (i > 0)
        {
            id.push_back(',');
        }
        const std::string k_Enc = EncodeMemoType(m_Program, rootArgs[i]);
        if (k_Enc.empty())
        {
            return false;
        }
        id += k_Enc;
    }
    id.push_back(')');
    const auto k_Vit = m_Program.m_VerifiedInstanceVerdicts.find(id);
    if (k_Vit == m_Program.m_VerifiedInstanceVerdicts.end())
    {
        return false;
    }
    const auto& v = k_Vit->second;
    if (!v.m_Passed || v.m_VerdictKey == Digest{} || v.m_TemplateDigest == Digest{} || v.m_LayoutDigest == Digest{} ||
        v.m_ImplDigest == Digest{} || v.m_ConstDigest == Digest{})
    {
        return false;
    }
    constexpr size_t k_MaxVerdictBypassExpansions = 4096;
    std::unordered_set<std::string> visitedNominals;
    std::set<std::pair<const Function*, std::string>> visitedCalls;
    std::vector<std::pair<const Function*, std::vector<Type>>> worklist;
    std::string rootArgsKey;
    for (const auto& a : rootArgs)
    {
        const std::string k_Enc = EncodeMemoType(m_Program, a);
        if (k_Enc.empty())
        {
            return false;
        }
        rootArgsKey += k_Enc + ',';
    }
    visitedCalls.emplace(&rootFunction, std::move(rootArgsKey));
    worklist.emplace_back(&rootFunction, rootArgs);
    for (size_t pos = 0; pos < worklist.size(); ++pos)
    {
        const auto [k_Fn, k_CurrentArgs] = worklist[pos];
        if (!k_Fn)
        {
            return false;
        }
        const auto k_UIt = m_FunctionUnits.find(k_Fn);
        if (k_UIt == m_FunctionUnits.end() || !UnitUnchanged(k_UIt->second))
        {
            return false;
        }
        for (const auto& gp : k_Fn->m_Generics)
        {
            for (const auto& [k_Iu, k_Iface] : gp.m_Interfaces)
            {
                (void)k_Iu;
                if (k_Iface)
                {
                    const auto k_Iit = m_InterfaceUnits.find(k_Iface);
                    if (k_Iit == m_InterfaceUnits.end() || !UnitUnchanged(k_Iit->second))
                    {
                        return false;
                    }
                }
            }
        }
        for (const auto& a : k_CurrentArgs)
        {
            if (!TypeUnchanged(a, visitedNominals))
            {
                return false;
            }
        }
        if (const auto k_EdgeIt = edgesByFunction.find(k_Fn); k_EdgeIt != edgesByFunction.end())
        {
            std::vector<std::optional<Type>> bound;
            bound.reserve(k_CurrentArgs.size());
            for (const auto& a : k_CurrentArgs)
            {
                bound.emplace_back(a);
            }
            for (const auto& edge : k_EdgeIt->second)
            {
                std::vector<Type> nextArgs;
                nextArgs.reserve(edge.m_Args.size());
                for (const auto& ea : edge.m_Args)
                {
                    nextArgs.push_back(SubstituteGeneric(m_Program, *k_Fn, ea, bound));
                    if (HasThreadBail())
                    {
                        return false;
                    }
                }
                std::string nextKey;
                for (const auto& a : nextArgs)
                {
                    const std::string k_Enc = EncodeMemoType(m_Program, a);
                    if (k_Enc.empty())
                    {
                        return false;
                    }
                    nextKey += k_Enc + ',';
                }
                if (visitedCalls.contains({edge.m_Callee, nextKey}))
                {
                    continue;
                }
                if (visitedCalls.size() >= k_MaxVerdictBypassExpansions)
                {
                    return false;
                }
                visitedCalls.emplace(edge.m_Callee, std::move(nextKey));
                worklist.emplace_back(edge.m_Callee, std::move(nextArgs));
            }
        }
    }
    return true;
}

} // namespace Agni
