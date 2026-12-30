#include "lowering/Backend.hpp"
#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "ir/Builder.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/CrossUnit.hpp"
#include "partition/Partition.hpp"
#include "source/SourceFile.hpp"

namespace Agni::Lowering
{
namespace
{
// G0.3 A3 (C5): appended to the symbol of an optional cross-unit copy (ImportBody).
constexpr char k_CopySuffix[] = ".copy";

[[nodiscard]]
auto RuntimeSignature(const IrTypes& types, const std::string& name, bool optAttrs) -> std::optional<Callee>
{
    // R5.1b: the raw `std::memory` trio, declared on first use only (no IR in
    // programs that never call it).
    const auto k_Pointer = types.Ptr();
    const auto k_I64 = types.I64();
    if (name.starts_with("agni_math_"))
    {
        // H7.7 (D920): the correctly-rounded math members of builtins.a (runtime/math.cpp),
        // declared on first use: f32 names end in `f`; sincos writes through two pointers.
        const auto k_Float = name.ends_with('f') ? types.F32() : types.F64();
        if (name.starts_with("agni_math_sincos"))
        {
            return Callee{name, types.VoidType(), {k_Float, k_Pointer, k_Pointer}, {}, {}};
        }
        if (name.starts_with("agni_math_hypot") || name.starts_with("agni_math_pow") ||
            name.starts_with("agni_math_atan2"))
        {
            return Callee{name, k_Float, {k_Float, k_Float}, {}, {}};
        }
        if (name.starts_with("agni_math_fma"))
        {
            return Callee{name, k_Float, {k_Float, k_Float, k_Float}, {}, {}}; // D931
        }
        return Callee{name, k_Float, {k_Float}, {}, {}};
    }
    if (name == "agni_cpu_detect")
    { // H7.4: runtime/cpu.c, fills agni_cpu_features
        return Callee{name, k_I64, {}, {}, {}};
    }
    if (name == "agni_rt_allocate")
    {
        Callee c{name, k_Pointer, {k_I64, k_I64}, {}, {}};
        if (optAttrs)
        {
            c.m_ResultAttributes = {{Attribute::NoAlias}};
        }
        return c;
    }
    if (name == "agni_try_allocate")
    { // RF1.l `try new`: (bytes, align, type label)
        Callee c{name, k_Pointer, {k_I64, k_I64, k_Pointer}, {}, {}};
        if (optAttrs)
        {
            c.m_ResultAttributes = {{Attribute::NoAlias}};
        }
        return c;
    }
    if (name == "agni_rt_deallocate")
    {
        return Callee{name, types.VoidType(), {k_Pointer, k_I64, k_I64}, {}, {}};
    }
    if (name == "agni_rt_reallocate")
    {
        return Callee{name, k_Pointer, {k_Pointer, k_I64, k_I64, k_I64}, {}, {}};
    }
    if (name == "agni_error_trace_record")
    {
        const auto k_I32 = types.I32();
        return Callee{name, types.VoidType(), {k_I32, k_Pointer, k_Pointer, k_I32, k_I32}, {}, {}};
    }
    return std::nullopt;
}

// A synthesized async drop helper may call a private function in a unit
// omitted from the active CGU list. Check summary ownership before importing.
[[nodiscard]]
auto PrivateDropOwner(const Program& program, const Partition& partition, const Function& function)
    -> std::optional<size_t>
{
    std::optional<size_t> owner;
    size_t buckets = 1;
    if (const auto k_Unit = partition.m_FunctionUnits.find(&function); k_Unit != partition.m_FunctionUnits.end())
    {
        owner = k_Unit->second;
        if (k_Unit->second < partition.m_UnitBuckets.size())
        {
            buckets = partition.m_UnitBuckets[k_Unit->second];
        }
    }
    else
    {
        for (const auto& candidate : partition.m_Cgus)
        {
            if (candidate.m_Instances)
            {
                continue;
            }
            const bool k_InCgu = std::ranges::any_of(candidate.m_Fns,
                                                     [&](const auto& cf)
                                                     {
                                                         return cf.m_Function == &function;
                                                     });
            if (k_InCgu)
            {
                owner = candidate.m_Unit;
                buckets = candidate.m_Buckets;
                break;
            }
        }
        if (!owner && function.m_SummarySkipped)
        {
            for (size_t u = 0; u < program.m_Units.size(); ++u)
            {
                const auto& sourceUnit = *program.m_Units[u];
                const bool k_InFunctions = std::ranges::any_of(sourceUnit.m_Module.m_Functions,
                                                               [&](const auto& cand)
                                                               {
                                                                   return &cand == &function;
                                                               }) ||
                                           std::ranges::any_of(sourceUnit.m_Module.m_SynthesizedMethods,
                                                               [&](const auto& cand)
                                                               {
                                                                   return cand.get() == &function;
                                                               });
                if (k_InFunctions)
                {
                    owner = u;
                    const size_t k_Bytes = sourceUnit.m_Source->m_Text.size();
                    buckets = std::max<size_t>(1, k_Bytes == 0 ? 0 : (k_Bytes - 1) / 65536 + 1);
                    break;
                }
            }
        }
    }
    if (owner && !CguVisible(partition, function, buckets))
    {
        return owner;
    }
    return std::nullopt;
}
} // namespace

auto Backend::ResolveCallee(const std::string& name, bool loopHot, size_t depth) -> std::optional<Callee>
{
    if (HasFailure())
    {
        return std::nullopt;
    }
    if (const auto k_Lazy = m_LazyPending.find(name); k_Lazy != m_LazyPending.end())
    {
        // RF1.i (D-C376): first reference to a function of this CGU: define it after all.
        const size_t k_Index = k_Lazy->second;
        m_LazyPending.erase(k_Lazy);
        m_Module.Declare(Signature(*m_Cgu.m_Fns[k_Index].m_Function));
        m_LowerQueue.push_back(k_Index);
        return std::nullopt; // registered here, so ModuleBuilder::callee finds it
    }
    const auto k_Found = m_Partition.m_Functions.find(name);
    if (k_Found == m_Partition.m_Functions.end())
    {
        return RuntimeSignature(m_Types, name, m_SafeOpt.m_Attrs);
    }
    if (k_Found->second->m_Builtin)
    {
        // SA.6 slice 3: a builtin has no body or symbol; the checker binds only direct
        // intrinsic calls (E9000-class guard so a stray call never reaches the linker).
        FailInternal("internal error: call to @runtime::builtin fn '" + name + "'");
        return std::nullopt;
    }
    if (m_Partition.m_CrossUnitInline && ImportBody(*k_Found->second, loopHot, depth))
    {
        return std::nullopt; // registered here, so ModuleBuilder::callee finds it
    }
    if ((m_InAsyncDrop || (m_LoweringFn && m_DropCopiedFns.contains(m_LoweringFn))) && !m_Cgu.m_WholeProgram &&
        !k_Found->second->m_Instance)
    {
        if (const auto k_Owner = PrivateDropOwner(m_Program, m_Partition, *k_Found->second))
        {
            if (k_Found->second->m_SummarySkipped)
            {
                FailSummaryStale();
                return std::nullopt;
            }
            const auto k_Copy = Signature(*k_Found->second);
            m_Copies.insert(k_Found->second);
            m_DropCopiedFns.insert(k_Found->second);
            m_Module.Declare(k_Copy);
            m_LowerQueue.push_back(m_Cgu.m_Fns.size() + m_Imports.size());
            m_Imports.push_back({*k_Owner, k_Found->second});
            return std::nullopt;
        }
    }
    return Signature(*k_Found->second);
}

auto Backend::ImportBody(const Function& f, bool loopHot, size_t depth) -> bool
{
    const auto k_Unit = m_Partition.m_FunctionUnits.find(&f);
    if (k_Unit == m_Partition.m_FunctionUnits.end())
    {
        return false;
    }
    if (m_Cgu.m_Instances || k_Unit->second != m_Cgu.m_Unit)
    {
        m_CrossUnitCallees.push_back(loopHot ? "*" + f.m_LinkName : f.m_LinkName);
    }
    const auto k_From = CopiedFrom(m_Partition, f, loopHot, depth);
    if (!k_From)
    {
        return false;
    }
    if (f.m_SummarySkipped)
    {
        // P2 a4b: a copy of a body this build never checked (its unit's summary skipped it: no
        // CGU copied it last build). The build reruns without summaries; nothing is stored.
        FailSummaryStale();
        return false;
    }
    auto copy = Signature(f);
    if (!f.m_Instance || m_Partition.m_InstancesOwned)
    {
        m_Copies.insert(&f);
        // G0.3 A3 (C5): a function another CGU defines too (visible, or an owned instance)
        // keeps that symbol for its address (FunctionPointer); its copy serves direct calls
        // under a symbol of its own. A private function has no other definition to name.
        if (f.m_Instance || CguVisible(m_Partition, f, m_Partition.m_UnitBuckets[*k_From]))
        {
            copy.m_Symbol = f.m_LinkName + k_CopySuffix;
        }
    }
    m_Module.Declare(copy);
    m_LowerQueue.push_back(m_Cgu.m_Fns.size() + m_Imports.size());
    m_Imports.push_back({*k_From, &f});
    return true;
}

auto Backend::FunctionPointer(const std::string& name) -> Value
{
    const Callee& target = m_Module.LookupCallee(name);
    if (!target.m_Symbol.ends_with(k_CopySuffix))
    {
        return m_Module.FunctionAddress(target);
    }
    // The original definition, under a registry key no link name spells.
    Callee original = target;
    original.m_Name = std::string(1, '\x01') + "addr " + name;
    original.m_Symbol = target.m_Symbol.substr(0, target.m_Symbol.size() - (sizeof k_CopySuffix - 1));
    return m_Module.FunctionAddress(m_Module.External(original));
}

auto Backend::TakeCrossUnitCallees() -> std::vector<std::string>
{
    auto names = std::move(m_CrossUnitCallees);
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

auto Backend::Linkage(const Function& f) const -> std::string
{
    if (m_Copies.contains(&f))
    {
        // P2 a3 (D-P2.30): a private copy, like an `available_externally` body but with the
        // local-linkage inlining bonus (a single-call helper inlines whatever its size), so the
        // map twin runs at whole-program speed (AE: 1.10-1.19x). A `fn(..)` pointer names the
        // original, not the copy (G0.3 A3, FunctionPointer); `export C fn`s are never copied.
        return "internal";
    }
    if (f.m_CAbi == Function::CAbi::Export && !f.m_Instance)
    {
        // R6a.1: a C caller links to it by its plain name; RF2.a1: a DLL exports it, F-038
        // (D-C387): only the root package's.
        return m_Options.m_DllExport && m_CurrentUnit < m_Program.m_Units.size() &&
                       LibraryExport(m_Program, *m_Program.m_Units[m_CurrentUnit], f)
                   ? "dllexport"
                   : "external";
    }
    if (f.m_Instance)
    {
        // D116: every CGU using a generic instance holds its own copy; the linker keeps one.
        // P2 b7 (D-P2.49): owned, its one instance shard defines it for every caller.
        if (m_Cgu.m_WholeProgram)
        {
            return "internal";
        }
        return m_Partition.m_InstancesOwned ? "hidden" : "linkonce_odr hidden";
    }
    return !m_Cgu.m_WholeProgram && CguVisible(m_Partition, f, m_Cgu.m_Buckets) ? "hidden" : "internal";
}
} // namespace Agni::Lowering
