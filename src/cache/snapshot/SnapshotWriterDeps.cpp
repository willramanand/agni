#include "cache/snapshot/SnapshotWriterInternal.hpp"

#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cache/snapshot/PointerLookup.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni::SnapshotInternal
{

namespace
{

auto IsBuiltinNominal(std::string_view name) -> bool
{
    if (name == "void" || name == "bool" || name == "char" || name == "never")
    {
        return true;
    }
    if (Type{std::string(name)}.Bits() != 0)
    {
        return true;
    }
    if (name.starts_with("Simd<"))
    {
        return true;
    }
    return false;
}

auto TrimAsciiWs(std::string_view s) -> std::string_view
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r'))
    {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r'))
    {
        s.remove_suffix(1);
    }
    return s;
}

auto SplitTopLevelArgs(std::string_view s) -> std::vector<std::string_view>
{
    std::vector<std::string_view> parts;
    size_t depth = 0;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); ++i)
    {
        const char k_C = s[i];
        if (k_C == '<' || k_C == '(' || k_C == '[')
        {
            ++depth;
        }
        else if ((k_C == '>' || k_C == ')' || k_C == ']') && depth > 0)
        {
            --depth;
        }
        else if (k_C == ',' && depth == 0)
        {
            parts.push_back(TrimAsciiWs(s.substr(start, i - start)));
            start = i + 1;
        }
    }
    if (start <= s.size())
    {
        const auto k_Tail = TrimAsciiWs(s.substr(start));
        if (!k_Tail.empty())
        {
            parts.push_back(k_Tail);
        }
    }
    return parts;
}

auto IsConstLiteralArg(std::string_view s) -> bool
{
    if (s.empty())
    {
        return false;
    }
    if (s == "true" || s == "false")
    {
        return true;
    }
    size_t i = (s[0] == '-' || s[0] == '+') ? 1 : 0;
    if (i >= s.size())
    {
        return false;
    }
    for (; i < s.size(); ++i)
    {
        if (s[i] < '0' || s[i] > '9')
        {
            return false;
        }
    }
    return true;
}

auto IsSimpleIdent(std::string_view s) -> bool
{
    if (s.empty())
    {
        return false;
    }
    const unsigned char k_C0 = static_cast<unsigned char>(s[0]);
    if ((k_C0 < 'A' || k_C0 > 'Z') && (k_C0 < 'a' || k_C0 > 'z') && k_C0 != '_')
    {
        return false;
    }
    for (size_t i = 1; i < s.size(); ++i)
    {
        const unsigned char k_C = static_cast<unsigned char>(s[i]);
        if ((k_C < 'A' || k_C > 'Z') && (k_C < 'a' || k_C > 'z') && (k_C < '0' || k_C > '9') && k_C != '_')
        {
            return false;
        }
    }
    return true;
}

} // namespace

// Extracts every `shipped_std` module referenced by `type` (returns false if it
// references any non-std nominal or interface type!).
auto CollectTypeStdModules(const Type& t, const Program& program, const PtrLookup& ptrs,
                           const std::unordered_set<std::string>& pureNominals,
                           const std::unordered_map<std::string, std::set<std::string>>& instanceDeps,
                           std::set<std::string>& outMods) -> bool
{
    if (t.m_Form == Type::Form::Parameter)
    {
        // A checked parameter may have come from a non-root user module. Its scope
        // is persisted both on the leaf and in instance names, so only ship std
        // binders.
        if (!t.m_ParameterScope.Empty())
        {
            const auto& scope = t.m_ParameterScope.Str();
            const auto k_Split = scope.rfind(':');
            if (k_Split == std::string::npos)
            {
                return false;
            }
            auto origin = scope.substr(0, k_Split);
            if (!ptrs.KnowsModule(origin))
            {
                return false;
            }
            outMods.insert(std::move(origin));
        }
        return true;
    }
    if (t.m_Form == Type::Form::Named)
    {
        const std::string& n = t.m_Name.Str();
        // A checked const generic argument (e.g. the 8 in SmallList<T, 8>) is
        // encoded as a named type but contributes no module dependency.
        if (IsConstArgument(t) || IsBuiltinNominal(n))
        {
            return !(t.m_Element &&
                     !CollectTypeStdModules(*t.m_Element, program, ptrs, pureNominals, instanceDeps, outMods));
        }
        if (const auto k_It = ptrs.m_NominalToMod.find(n); k_It != ptrs.m_NominalToMod.end())
        {
            outMods.insert(k_It->second);
            return true;
        }
        if (pureNominals.contains(n))
        {
            if (const auto k_Dit = instanceDeps.find(n); k_Dit != instanceDeps.end())
            {
                outMods.insert(k_Dit->second.begin(), k_Dit->second.end());
            }
            return true;
        }
        return false;
    }
    if (t.m_Form == Type::Form::Interface)
    {
        if (t.m_Params)
        {
            for (const auto& p : *t.m_Params)
            {
                if (!CollectTypeStdModules(p, program, ptrs, pureNominals, instanceDeps, outMods))
                {
                    return false;
                }
            }
            return !(t.m_Element &&
                     !CollectTypeStdModules(*t.m_Element, program, ptrs, pureNominals, instanceDeps, outMods));
        }
        const std::string& n = t.m_Name.Str();
        const auto k_Dot = n.rfind('.');
        if (k_Dot != std::string::npos)
        {
            const std::string k_Mod = n.substr(0, k_Dot);
            if (ptrs.KnowsModule(k_Mod))
            {
                outMods.insert(k_Mod);
                return true;
            }
        }
        return false;
    }
    if (t.m_Element && !CollectTypeStdModules(*t.m_Element, program, ptrs, pureNominals, instanceDeps, outMods))
    {
        return false;
    }
    if (t.m_Error && !CollectTypeStdModules(*t.m_Error, program, ptrs, pureNominals, instanceDeps, outMods))
    {
        return false;
    }
    if (t.m_Params)
    {
        for (const auto& p : *t.m_Params)
        {
            if (!CollectTypeStdModules(p, program, ptrs, pureNominals, instanceDeps, outMods))
            {
                return false;
            }
        }
    }
    return true;
}

auto CollectTargetKeyStdModules(const std::string& rawTarget, const PtrLookup& ptrs,
                                const std::unordered_set<std::string>& pureNominals,
                                const std::unordered_map<std::string, std::set<std::string>>& instanceDeps,
                                std::set<std::string>& outMods, size_t depth, bool allowTypeParam) -> bool
{
    if (depth > 64)
    {
        return false;
    }
    const std::string_view k_Tv = TrimAsciiWs(rawTarget);
    if (k_Tv.empty())
    {
        return false;
    }
    const std::string k_Target = NormalizeDisplayDots(k_Tv);
    if (const auto k_It = ptrs.m_NominalToMod.find(k_Target); k_It != ptrs.m_NominalToMod.end())
    {
        outMods.insert(k_It->second);
        return true;
    }
    if (pureNominals.contains(k_Target))
    {
        if (const auto k_Dit = instanceDeps.find(k_Target); k_Dit != instanceDeps.end())
        {
            outMods.insert(k_Dit->second.begin(), k_Dit->second.end());
        }
        return true;
    }
    if (IsBuiltinNominal(k_Target) || k_Target == "Slice" || k_Target == "SliceMut" || k_Target == "Option" ||
        k_Target == "Result" || k_Target == "void" || k_Target == "never" || k_Target == "Self" ||
        IsConstLiteralArg(k_Tv))
    {
        return true;
    }
    // Strip reference / ownership / pointer / const prefixes recursively.
    for (const std::string_view k_Prefix : {"&mut ", "&", "own ", "const ", "*mut ", "*const ", "*"})
    {
        if (k_Tv.starts_with(k_Prefix))
        {
            return CollectTargetKeyStdModules(std::string(k_Tv.substr(k_Prefix.size())), ptrs, pureNominals,
                                              instanceDeps, outMods, depth + 1, allowTypeParam);
        }
    }
    // Optional suffix `T?`
    if (k_Tv.size() > 1 && k_Tv.back() == '?')
    {
        return CollectTargetKeyStdModules(std::string(k_Tv.substr(0, k_Tv.size() - 1)), ptrs, pureNominals,
                                          instanceDeps, outMods, depth + 1, allowTypeParam);
    }
    // Array suffix `T[N]`
    if (k_Tv.size() > 2 && k_Tv.back() == ']')
    {
        size_t d = 0;
        for (size_t i = k_Tv.size(); i-- > 0;)
        {
            if (k_Tv[i] == ']')
            {
                ++d;
            }
            else if (k_Tv[i] == '[')
            {
                --d;
                if (d == 0)
                {
                    return CollectTargetKeyStdModules(std::string(k_Tv.substr(0, i)), ptrs, pureNominals, instanceDeps,
                                                      outMods, depth + 1, allowTypeParam);
                }
            }
        }
    }
    // Tuple `(A, B, ...)`
    if (k_Tv.size() >= 2 && k_Tv.front() == '(' && k_Tv.back() == ')')
    {
        const auto k_Elems = SplitTopLevelArgs(k_Tv.substr(1, k_Tv.size() - 2));
        for (const auto k_E : k_Elems)
        {
            if (!CollectTargetKeyStdModules(std::string(k_E), ptrs, pureNominals, instanceDeps, outMods, depth + 1,
                                            allowTypeParam))
            {
                return false;
            }
        }
        return true;
    }
    // Composite generic / wrapper `Base<Arg1, Arg2, ...>` (e.g. `Slice<T>`,
    // `SliceMut<T>`, `Option<T>`, `Result<T, E>`, `std.collection.ArrayList<T>`)
    if (k_Tv.back() == '>')
    {
        size_t d = 0;
        size_t lt = std::string_view::npos;
        for (size_t i = k_Tv.size(); i-- > 0;)
        {
            if (k_Tv[i] == '>')
            {
                ++d;
            }
            else if (k_Tv[i] == '<')
            {
                --d;
                if (d == 0)
                {
                    lt = i;
                    break;
                }
            }
        }
        if (lt != std::string_view::npos && lt > 0)
        {
            const std::string k_Base(TrimAsciiWs(k_Tv.substr(0, lt)));
            if (!CollectTargetKeyStdModules(k_Base, ptrs, pureNominals, instanceDeps, outMods, depth + 1,
                                            allowTypeParam))
            {
                return false;
            }
            const auto k_Args = SplitTopLevelArgs(k_Tv.substr(lt + 1, k_Tv.size() - lt - 2));
            for (const auto k_A : k_Args)
            {
                if (!CollectTargetKeyStdModules(std::string(k_A), ptrs, pureNominals, instanceDeps, outMods, depth + 1,
                                                allowTypeParam))
                {
                    return false;
                }
            }
            return true;
        }
    }
    if (allowTypeParam && IsSimpleIdent(k_Tv))
    {
        return true;
    }
    return false;
}

auto CollectArgsTextStdModules(std::string_view argsText, const PtrLookup& ptrs,
                               const std::unordered_set<std::string>& pureNominals,
                               const std::unordered_map<std::string, std::set<std::string>>& instanceDeps,
                               std::set<std::string>& outMods) -> bool
{
    const auto k_Trimmed = TrimAsciiWs(argsText);
    if (k_Trimmed.empty())
    {
        return true;
    }
    for (const auto k_Arg : SplitTopLevelArgs(k_Trimmed))
    {
        if (!CollectTargetKeyStdModules(std::string(k_Arg), ptrs, pureNominals, instanceDeps, outMods, 0, true))
        {
            return false;
        }
    }
    return true;
}

auto ToSortedVec(const std::set<std::string>& s) -> std::vector<std::string>
{
    return {s.begin(), s.end()};
}

auto ClassifyPureStdInstances(const Program& program, const PtrLookup& ptrs, bool isPkgMode) -> PureStdSelection
{
    PureStdSelection out;
    for (const auto& [k_N, k_M] : ptrs.m_NominalToMod)
    {
        out.m_PureNominals.insert(k_N);
        out.m_InstanceDeps[k_N].insert(k_M);
    }

    std::unordered_set<const void*> added;
    bool grew = true;
    while (grew)
    {
        grew = false;
        for (const auto& s : program.m_StructureInstances)
        {
            if (!s || added.contains(s.get()) || s->m_Poisoned)
            {
                continue;
            }
            if (!s->m_InstanceOf)
            {
                continue;
            }
            // A generic closure's env instance (`$closure0$env<R, F>`) needs its env
            // template kept first (its `instance_of` is written by name, resolved
            // after env decode).
            const auto k_Env = ptrs.m_ClosureEnvToMod.find(s->m_InstanceOf);
            const bool k_OfEnv = k_Env != ptrs.m_ClosureEnvToMod.end();
            if (k_OfEnv ? !added.contains(s->m_InstanceOf) : !ptrs.m_StructToRef.contains(s->m_InstanceOf))
            {
                continue;
            }
            const bool k_Parametric = s->m_Type.m_Traits && s->m_Type.m_Traits->m_Parametric;
            // In package mode `units[0]` is the package's entry module, not an
            // ephemeral root.
            if (!isPkgMode && k_Parametric && s->m_RootMade && !s->m_NonRootUsed)
            {
                continue;
            }
            std::set<std::string> deps;
            if (k_OfEnv)
            {
                deps = out.m_InstanceDeps[s->m_InstanceOf->m_Type.m_Name.Str()];
                deps.insert(k_Env->second);
            }
            else
            {
                deps.insert(ptrs.m_StructToRef.at(s->m_InstanceOf).m_ModuleName);
            }
            bool ok = true;
            for (const auto& a : s->m_InstanceArgs)
            {
                if (!CollectTypeStdModules(a, program, ptrs, out.m_PureNominals, out.m_InstanceDeps, deps))
                {
                    ok = false;
                    break;
                }
            }
            if (ok)
            {
                added.insert(s.get());
                out.m_PureNominals.insert(s->m_Type.m_Name.Str());
                out.m_InstanceDeps[s->m_Type.m_Name.Str()] = std::move(deps);
                out.m_KeepStructInsts.push_back(s.get());
                grew = true;
            }
        }
        for (const auto& e : program.m_EnumerationInstances)
        {
            if (!e || added.contains(e.get()) || e->m_Poisoned)
            {
                continue;
            }
            if (!e->m_InstanceOf || !ptrs.m_EnumToRef.contains(e->m_InstanceOf))
            {
                continue;
            }
            const bool k_Parametric = e->m_Type.m_Traits && e->m_Type.m_Traits->m_Parametric;
            if (!isPkgMode && k_Parametric && e->m_RootMade && !e->m_NonRootUsed)
            {
                continue;
            }
            std::set<std::string> deps;
            deps.insert(ptrs.m_EnumToRef.at(e->m_InstanceOf).m_ModuleName);
            bool ok = true;
            for (const auto& a : e->m_InstanceArgs)
            {
                if (!CollectTypeStdModules(a, program, ptrs, out.m_PureNominals, out.m_InstanceDeps, deps))
                {
                    ok = false;
                    break;
                }
            }
            if (ok)
            {
                added.insert(e.get());
                out.m_PureNominals.insert(e->m_Type.m_Name.Str());
                out.m_InstanceDeps[e->m_Type.m_Name.Str()] = std::move(deps);
                out.m_KeepEnumInsts.push_back(e.get());
                grew = true;
            }
        }
        for (const auto& t : program.m_TupleStructures)
        {
            if (!t || added.contains(t.get()) || t->m_Poisoned)
            {
                continue;
            }
            const bool k_Parametric = t->m_Type.m_Traits && t->m_Type.m_Traits->m_Parametric;
            if (!isPkgMode && k_Parametric && t->m_RootMade && !t->m_NonRootUsed)
            {
                continue;
            }
            std::set<std::string> deps;
            bool ok = true;
            for (const auto& fld : t->m_Fields)
            {
                if (!CollectTypeStdModules(fld.m_Type, program, ptrs, out.m_PureNominals, out.m_InstanceDeps, deps))
                {
                    ok = false;
                    break;
                }
            }
            if (ok)
            {
                added.insert(t.get());
                out.m_PureNominals.insert(t->m_Type.m_Name.Str());
                out.m_InstanceDeps[t->m_Type.m_Name.Str()] = std::move(deps);
                out.m_KeepTuples.push_back(t.get());
                grew = true;
            }
        }
        for (const auto& c : program.m_ClosureEnvironments)
        {
            if (!c || added.contains(c.get()) || c->m_Poisoned)
            {
                continue;
            }
            // A closure's env or, G5.0, an async fn's operation type.
            const Function* owner = c->m_Closure ? c->m_Closure : c->m_AsyncFn;
            if (!owner || !ptrs.m_FnToRef.contains(owner))
            {
                continue;
            }
            std::set<std::string> deps;
            deps.insert(ptrs.m_FnToRef.at(owner).m_ModuleName);
            bool ok = true;
            for (const auto& fld : c->m_Fields)
            {
                if (!CollectTypeStdModules(fld.m_Type, program, ptrs, out.m_PureNominals, out.m_InstanceDeps, deps))
                {
                    ok = false;
                    break;
                }
            }
            if (ok)
            {
                added.insert(c.get());
                out.m_PureNominals.insert(c->m_Type.m_Name.Str());
                out.m_InstanceDeps[c->m_Type.m_Name.Str()] = std::move(deps);
                out.m_KeepClosures.push_back(c.get());
                grew = true;
            }
        }
        for (const auto& rs : program.m_ResultShapes)
        {
            if (!rs || added.contains(rs.get()) || rs->m_Poisoned || rs->m_PostCheckOnly)
            {
                continue;
            }
            if (!ptrs.m_StdModules.contains(rs->m_ModuleName) && rs->m_ImportPhase == Program::k_PhaseNever)
            {
                continue;
            }
            std::set<std::string> deps;
            if (!CollectTypeStdModules(rs->m_Type, program, ptrs, out.m_PureNominals, out.m_InstanceDeps, deps))
            {
                continue;
            }
            added.insert(rs.get());
            out.m_PureNominals.insert(rs->m_Name);
            out.m_InstanceDeps[rs->m_Name] = std::move(deps);
            out.m_KeepResults.push_back(rs.get());
            grew = true;
        }
    }

    // Std-pure instances (std template, std-only args) left out only because
    // their template has no snapshot ref: a warm build would miss them (the
    // `$closure0$env<R, F>` E0102 class).
    const auto k_AuditInstance = [&](const void* inst, const std::string& name, const std::string& templateModule,
                                     bool parametric, bool rootMade, bool nonRootUsed, const std::vector<Type>& args)
    {
        if (added.contains(inst) || (!isPkgMode && parametric && rootMade && !nonRootUsed) ||
            !ptrs.m_StdModules.contains(templateModule))
        {
            return;
        }
        std::set<std::string> deps;
        for (const auto& a : args)
        {
            if (!CollectTypeStdModules(a, program, ptrs, out.m_PureNominals, out.m_InstanceDeps, deps))
            {
                return;
            }
        }
        out.m_Unwritable.push_back(name);
    };
    for (const auto& s : program.m_StructureInstances)
    {
        if (s && !s->m_Poisoned && s->m_InstanceOf)
        {
            k_AuditInstance(s.get(), s->m_Type.m_Name.Str(), s->m_InstanceOf->m_ModuleName,
                            s->m_Type.m_Traits && s->m_Type.m_Traits->m_Parametric, s->m_RootMade, s->m_NonRootUsed,
                            s->m_InstanceArgs);
        }
    }
    for (const auto& e : program.m_EnumerationInstances)
    {
        if (e && !e->m_Poisoned && e->m_InstanceOf)
        {
            k_AuditInstance(e.get(), e->m_Type.m_Name.Str(), e->m_InstanceOf->m_ModuleName,
                            e->m_Type.m_Traits && e->m_Type.m_Traits->m_Parametric, e->m_RootMade, e->m_NonRootUsed,
                            e->m_InstanceArgs);
        }
    }
    return out;
}

} // namespace Agni::SnapshotInternal
