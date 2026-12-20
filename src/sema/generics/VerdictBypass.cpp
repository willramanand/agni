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
#include "sema/generics/bindings.h"
#include "sema/generics/parameters.h"

namespace Agni
{

namespace
{
auto BuildFunctionUnitMap(const Program& program) -> std::unordered_map<const Function*, size_t>
{
    std::unordered_map<const Function*, size_t> map;
    for (size_t u = 0; u < program.units.size(); ++u)
    {
        if (!program.units[u])
        {
            continue;
        }
        for (const auto& f : program.units[u]->module.functions)
        {
            map.emplace(&f, u);
        }
        for (const auto& fp : program.units[u]->module.synthesized_methods)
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
    if (m_Program.verified_instance_verdicts.empty())
    {
        return;
    }
    m_FunctionUnits = BuildFunctionUnitMap(m_Program);
    for (size_t u = 0; u < m_Program.units.size(); ++u)
    {
        if (!m_Program.units[u])
        {
            continue;
        }
        const auto& mod = m_Program.units[u]->module;
        m_ModuleUnits.emplace(&mod, u);
        for (const auto& s : mod.structures)
        {
            if (!s.type.name.empty())
            {
                m_NominalUnits.emplace(s.type.name.str(), u);
            }
        }
        for (const auto& e : mod.enumerations)
        {
            if (!e.type.name.empty())
            {
                m_NominalUnits.emplace(e.type.name.str(), u);
            }
        }
        for (const auto& iface : mod.interfaces)
        {
            m_InterfaceUnits.emplace(&iface, u);
        }
    }
    auto addImplementation = [&](const std::string& target_name, size_t u)
    {
        if (target_name.empty() || u >= m_Program.units.size())
        {
            return;
        }
        auto& list = m_ImplementationUnits[target_name];
        if (std::ranges::find(list, u) == list.end())
        {
            list.push_back(u);
        }
    };
    for (const auto& [key, mod] : m_Program.conformance_homes)
    {
        if (const auto mit = m_ModuleUnits.find(mod); mit != m_ModuleUnits.end())
        {
            addImplementation(std::get<1>(key), mit->second);
        }
    }
    for (const auto& [key, entry] : m_Program.conformance_methods)
    {
        if (const auto mit = m_ModuleUnits.find(entry.second); mit != m_ModuleUnits.end())
        {
            addImplementation(std::get<1>(key), mit->second);
        }
    }
    for (size_t u = 0; u < m_Program.units.size(); ++u)
    {
        if (!m_Program.units[u])
        {
            continue;
        }
        for (const auto& sr : m_Program.units[u]->module.statement_records)
        {
            if (sr.resolved_target && !sr.resolved_target->name.empty())
            {
                addImplementation(sr.resolved_target->name.str(), u);
            }
            else if (!sr.target.name.empty())
            {
                addImplementation(sr.target.name.str(), u);
            }
        }
    }
}

auto VerdictBypassContext::UnitUnchanged(size_t unit) const -> bool
{
    if (unit >= m_Program.units.size() || !m_Program.units[unit])
    {
        return false;
    }
    if (m_Program.units[unit]->snapshot_hydrated)
    {
        return true;
    }
    if (!m_Program.body_summaries || !m_Program.body_summaries->Skips(unit) ||
        unit >= m_Program.body_summaries->predict.size() || unit >= m_Program.body_summaries->used.size() ||
        !m_Program.body_summaries->used[unit])
    {
        return false;
    }
    // Only treat the unit unchanged for generic verdicts when its full upstream
    // surface prediction matches (`by_predict`), never on a partial `by_source`
    // facet cutoff.
    return DigestEqual(m_Program.body_summaries->used[unit]->predict, m_Program.body_summaries->predict[unit]);
}

auto VerdictBypassContext::NominalOwnerUnit(const Type& t, const Structure*& outStructure,
                                            const Enumeration*& outEnumeration) const -> size_t
{
    outStructure = nullptr;
    outEnumeration = nullptr;
    if (m_Program.structures)
    {
        if (const auto sit = m_Program.structures->find(t.name.str());
            sit != m_Program.structures->end() && sit->second)
        {
            outStructure = sit->second->instance_of ? sit->second->instance_of : sit->second;
        }
    }
    if (m_Program.enumerations)
    {
        if (const auto eit = m_Program.enumerations->find(t.name.str());
            eit != m_Program.enumerations->end() && eit->second)
        {
            outEnumeration = eit->second->instance_of ? eit->second->instance_of : eit->second;
        }
    }
    if (const auto nit = m_NominalUnits.find(t.name.str()); nit != m_NominalUnits.end())
    {
        return nit->second;
    }
    if (outStructure)
    {
        if (!outStructure->type.name.empty())
        {
            if (const auto nit = m_NominalUnits.find(outStructure->type.name.str()); nit != m_NominalUnits.end())
            {
                return nit->second;
            }
        }
        if (outStructure->generic_unit)
        {
            for (size_t u = 0; u < m_Program.units.size(); ++u)
            {
                if (m_Program.units[u].get() == outStructure->generic_unit)
                {
                    return u;
                }
            }
        }
    }
    if (outEnumeration)
    {
        if (!outEnumeration->type.name.empty())
        {
            if (const auto nit = m_NominalUnits.find(outEnumeration->type.name.str()); nit != m_NominalUnits.end())
            {
                return nit->second;
            }
        }
        if (outEnumeration->generic_unit)
        {
            for (size_t u = 0; u < m_Program.units.size(); ++u)
            {
                if (m_Program.units[u].get() == outEnumeration->generic_unit)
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
    if (t.form == Type::Named)
    {
        const Structure* st = nullptr;
        const Enumeration* en = nullptr;
        const size_t owner = NominalOwnerUnit(t, st, en);
        if (owner == SIZE_MAX || !UnitUnchanged(owner) || !ImplUnitsUnchanged(t.name.str()))
        {
            return false;
        }
        if (st && !st->type.name.empty() && !ImplUnitsUnchanged(st->type.name.str()))
        {
            return false;
        }
        if (en && !en->type.name.empty() && !ImplUnitsUnchanged(en->type.name.str()))
        {
            return false;
        }
        if (visitedNominals.insert(t.name.str()).second)
        {
            if (st)
            {
                for (const auto& fld : st->fields)
                {
                    if (!TypeUnchanged(fld.type, visitedNominals))
                    {
                        return false;
                    }
                }
            }
            if (en)
            {
                for (const auto& var : en->variants)
                {
                    for (const auto& fld : var.fields)
                    {
                        if (!TypeUnchanged(fld.type, visitedNominals))
                        {
                            return false;
                        }
                    }
                }
            }
        }
    }
    if (t.element && !TypeUnchanged(*t.element, visitedNominals))
    {
        return false;
    }
    if (t.error && !TypeUnchanged(*t.error, visitedNominals))
    {
        return false;
    }
    if (t.args)
    {
        for (const auto& a : *t.args)
        {
            if (!TypeUnchanged(a.type, visitedNominals))
            {
                return false;
            }
        }
    }
    if (t.params)
    {
        for (const auto& p : *t.params)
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
    if (m_Program.verified_instance_verdicts.empty() || rootFunction.link_name.empty())
    {
        return false;
    }
    std::string id = rootFunction.link_name + "(";
    for (size_t i = 0; i < rootArgs.size(); ++i)
    {
        if (i > 0)
        {
            id.push_back(',');
        }
        const std::string enc = encode_memo_type(m_Program, rootArgs[i]);
        if (enc.empty())
        {
            return false;
        }
        id += enc;
    }
    id.push_back(')');
    const auto vit = m_Program.verified_instance_verdicts.find(id);
    if (vit == m_Program.verified_instance_verdicts.end())
    {
        return false;
    }
    const auto& v = vit->second;
    if (!v.passed || v.verdict_key == Digest{} || v.template_digest == Digest{} || v.layout_digest == Digest{} ||
        v.impl_digest == Digest{} || v.const_digest == Digest{})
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
            args_key += display_type(a) + ',';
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
        for (const auto& gp : fn->generics)
        {
            for (const auto& [iu, iface] : gp.interfaces)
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
                nextArgs.reserve(edge.args.size());
                for (const auto& ea : edge.args)
                {
                    nextArgs.push_back(SubstituteGeneric(m_Program, *fn, ea, bound));
                    if (HasThreadBail())
                    {
                        return false;
                    }
                }
                worklist.emplace_back(edge.callee, std::move(nextArgs));
            }
        }
    }
    return true;
}

} // namespace Agni
