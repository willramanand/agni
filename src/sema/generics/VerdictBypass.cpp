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
#include "model/Display.hpp"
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
    auto addImplementation = [&](const std::string& target_name, size_t u)
    {
        if (target_name.empty() || u >= m_Program.m_Units.size())
        {
            return;
        }
        auto& list = m_ImplementationUnits[target_name];
        if (std::ranges::find(list, u) == list.end())
        {
            list.push_back(u);
        }
    };
    for (const auto& [key, mod] : m_Program.m_ConformanceHomes)
    {
        if (const auto mit = m_ModuleUnits.find(mod); mit != m_ModuleUnits.end())
        {
            addImplementation(std::get<1>(key), mit->second);
        }
    }
    for (const auto& [key, entry] : m_Program.m_ConformanceMethods)
    {
        if (const auto mit = m_ModuleUnits.find(entry.second); mit != m_ModuleUnits.end())
        {
            addImplementation(std::get<1>(key), mit->second);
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
                addImplementation(sr.m_ResolvedTarget->m_Name.Str(), u);
            }
            else if (!sr.m_Target.m_Name.Empty())
            {
                addImplementation(sr.m_Target.m_Name.Str(), u);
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
    if (m_Program.m_Units[unit]->m_SnapshotHydrated)
    {
        return true;
    }
    if (!m_Program.m_BodySummaries || !m_Program.m_BodySummaries->Skips(unit) ||
        unit >= m_Program.m_BodySummaries->m_Predict.size() || unit >= m_Program.m_BodySummaries->m_Used.size() ||
        !m_Program.m_BodySummaries->m_Used[unit])
    {
        return false;
    }
    // Only treat the unit unchanged for generic verdicts when its full upstream
    // surface prediction matches (`by_predict`), never on a partial `by_source`
    // facet cutoff.
    return DigestEqual(m_Program.m_BodySummaries->m_Used[unit]->m_Predict, m_Program.m_BodySummaries->m_Predict[unit]);
}

auto VerdictBypassContext::NominalOwnerUnit(const Type& t, const Structure*& outStructure,
                                            const Enumeration*& outEnumeration) const -> size_t
{
    outStructure = nullptr;
    outEnumeration = nullptr;
    if (m_Program.m_Structures)
    {
        if (const auto sit = m_Program.m_Structures->find(t.m_Name.Str());
            sit != m_Program.m_Structures->end() && sit->second)
        {
            outStructure = sit->second->m_InstanceOf ? sit->second->m_InstanceOf : sit->second;
        }
    }
    if (m_Program.m_Enumerations)
    {
        if (const auto eit = m_Program.m_Enumerations->find(t.m_Name.Str());
            eit != m_Program.m_Enumerations->end() && eit->second)
        {
            outEnumeration = eit->second->m_InstanceOf ? eit->second->m_InstanceOf : eit->second;
        }
    }
    if (const auto nit = m_NominalUnits.find(t.m_Name.Str()); nit != m_NominalUnits.end())
    {
        return nit->second;
    }
    if (outStructure)
    {
        if (!outStructure->m_Type.m_Name.Empty())
        {
            if (const auto nit = m_NominalUnits.find(outStructure->m_Type.m_Name.Str()); nit != m_NominalUnits.end())
            {
                return nit->second;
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
            if (const auto nit = m_NominalUnits.find(outEnumeration->m_Type.m_Name.Str()); nit != m_NominalUnits.end())
            {
                return nit->second;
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
    const auto it = m_ImplementationUnits.find(std::string(name));
    if (it == m_ImplementationUnits.end())
    {
        return true;
    }
    return std::ranges::all_of(it->second,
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
        const size_t owner = NominalOwnerUnit(t, st, en);
        if (owner == SIZE_MAX || !UnitUnchanged(owner) || !ImplUnitsUnchanged(t.m_Name.Str()))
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
        const std::string enc = EncodeMemoType(m_Program, rootArgs[i]);
        if (enc.empty())
        {
            return false;
        }
        id += enc;
    }
    id.push_back(')');
    const auto vit = m_Program.m_VerifiedInstanceVerdicts.find(id);
    if (vit == m_Program.m_VerifiedInstanceVerdicts.end())
    {
        return false;
    }
    const auto& v = vit->second;
    if (!v.m_Passed || v.m_VerdictKey == Digest{} || v.m_TemplateDigest == Digest{} || v.m_LayoutDigest == Digest{} ||
        v.m_ImplDigest == Digest{} || v.m_ConstDigest == Digest{})
    {
        return false;
    }
    std::unordered_set<std::string> visitedNominals;
    std::set<std::pair<const Function*, std::string>> visitedCalls;
    std::vector<std::pair<const Function*, std::vector<Type>>> worklist{{&rootFunction, rootArgs}};
    for (size_t pos = 0; pos < worklist.size(); ++pos)
    {
        const auto [fn, currentArgs] = worklist[pos];
        if (!fn)
        {
            return false;
        }
        std::string args_key;
        for (const auto& a : currentArgs)
        {
            args_key += DisplayType(a) + ',';
        }
        if (!visitedCalls.emplace(fn, args_key).second)
        {
            continue;
        }
        const auto u_it = m_FunctionUnits.find(fn);
        if (u_it == m_FunctionUnits.end() || !UnitUnchanged(u_it->second))
        {
            return false;
        }
        for (const auto& gp : fn->m_Generics)
        {
            for (const auto& [iu, iface] : gp.m_Interfaces)
            {
                (void)iu;
                if (iface)
                {
                    const auto iit = m_InterfaceUnits.find(iface);
                    if (iit == m_InterfaceUnits.end() || !UnitUnchanged(iit->second))
                    {
                        return false;
                    }
                }
            }
        }
        for (const auto& a : currentArgs)
        {
            if (!TypeUnchanged(a, visitedNominals))
            {
                return false;
            }
        }
        if (const auto edge_it = edgesByFunction.find(fn); edge_it != edgesByFunction.end())
        {
            std::vector<std::optional<Type>> bound;
            bound.reserve(currentArgs.size());
            for (const auto& a : currentArgs)
            {
                bound.push_back(a);
            }
            for (const auto& edge : edge_it->second)
            {
                std::vector<Type> nextArgs;
                nextArgs.reserve(edge.m_Args.size());
                for (const auto& ea : edge.m_Args)
                {
                    nextArgs.push_back(SubstituteGeneric(m_Program, *fn, ea, bound));
                    if (HasThreadBail())
                    {
                        return false;
                    }
                }
                worklist.emplace_back(edge.m_Callee, std::move(nextArgs));
            }
        }
    }
    return true;
}

} // namespace Agni
