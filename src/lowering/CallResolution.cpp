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
auto RuntimeSignature(IrTypes& types, const std::string& name) -> std::optional<Callee>
{
    // R5.1b: the raw `std::memory` trio, declared on first use only (no IR in
    // programs that never call it).
    const auto k_Pointer = types.ptr();
    const auto k_I64 = types.i64();
    if (name.starts_with("crux_math_"))
    {
        // H7.7 (D920): the correctly-rounded math members of builtins.a (runtime/math.cpp),
        // declared on first use: f32 names end in `f`; sincos writes through two pointers.
        const auto k_Float = name.ends_with('f') ? types.f32() : types.f64();
        if (name.starts_with("crux_math_sincos"))
        {
            return Callee{name, types.void_type(), {k_Float, k_Pointer, k_Pointer}, {}, {}};
        }
        if (name.starts_with("crux_math_hypot") || name.starts_with("crux_math_pow") ||
            name.starts_with("crux_math_atan2"))
        {
            return Callee{name, k_Float, {k_Float, k_Float}, {}, {}};
        }
        if (name.starts_with("crux_math_fma"))
        {
            return Callee{name, k_Float, {k_Float, k_Float, k_Float}, {}, {}}; // D931
        }
        return Callee{name, k_Float, {k_Float}, {}, {}};
    }
    if (name == "crux_cpu_detect")
    { // H7.4: runtime/cpu.c, fills crux_cpu_features
        return Callee{name, k_I64, {}, {}, {}};
    }
    if (name == "crux_rt_allocate")
    {
        return Callee{name, k_Pointer, {k_I64, k_I64}, {}, {}};
    }
    if (name == "crux_try_allocate")
    { // RF1.l `try new`: (bytes, align, type label)
        return Callee{name, k_Pointer, {k_I64, k_I64, k_Pointer}, {}, {}};
    }
    if (name == "crux_rt_deallocate")
    {
        return Callee{name, types.void_type(), {k_Pointer, k_I64, k_I64}, {}, {}};
    }
    if (name == "crux_rt_reallocate")
    {
        return Callee{name, k_Pointer, {k_Pointer, k_I64, k_I64, k_I64}, {}, {}};
    }
    if (name == "crux_error_trace_record")
    {
        const auto k_I32 = types.i32();
        return Callee{name, types.void_type(), {k_I32, k_Pointer, k_Pointer, k_I32, k_I32}, {}, {}};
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
    if (const auto k_Unit = partition.function_units.find(&function); k_Unit != partition.function_units.end())
    {
        owner = k_Unit->second;
        if (k_Unit->second < partition.unit_buckets.size())
        {
            buckets = partition.unit_buckets[k_Unit->second];
        }
    }
    else
    {
        for (const auto& candidate : partition.cgus)
        {
            if (candidate.instances)
            {
                continue;
            }
            const bool k_InCgu = std::ranges::any_of(candidate.fns,
                                                     [&](const auto& cf)
                                                     {
                                                         return cf.function == &function;
                                                     });
            if (k_InCgu)
            {
                owner = candidate.unit;
                buckets = candidate.buckets;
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
    if (has_failure())
    {
        return std::nullopt;
    }
    if (const auto k_Lazy = lazy_pending.find(name); k_Lazy != lazy_pending.end())
    {
        // RF1.i (D-C376): first reference to a function of this CGU: define it after all.
        const size_t k_Index = k_Lazy->second;
        lazy_pending.erase(k_Lazy);
        module.declare(signature(*cgu.fns[k_Index].function));
        lower_queue.push_back(k_Index);
        return std::nullopt; // registered here, so ModuleBuilder::callee finds it
    }
    const auto k_Found = partition.functions.find(name);
    if (k_Found == partition.functions.end())
    {
        return RuntimeSignature(types, name);
    }
    if (k_Found->second->m_Builtin)
    {
        // SA.6 slice 3: a builtin has no body or symbol; the checker binds only direct
        // intrinsic calls (E9000-class guard so a stray call never reaches the linker).
        fail_internal("internal error: call to @runtime::builtin fn '" + name + "'");
        return std::nullopt;
    }
    if (partition.cross_unit_inline && ImportBody(*k_Found->second, loopHot, depth))
    {
        return std::nullopt; // registered here, so ModuleBuilder::callee finds it
    }
    if ((in_async_drop || (lowering_fn && drop_copied_fns.contains(lowering_fn))) && !cgu.whole_program &&
        !k_Found->second->m_Instance)
    {
        if (const auto k_Owner = PrivateDropOwner(program, partition, *k_Found->second))
        {
            if (k_Found->second->m_SummarySkipped)
            {
                fail_summary_stale();
                return std::nullopt;
            }
            auto copy = signature(*k_Found->second);
            copies.insert(k_Found->second);
            drop_copied_fns.insert(k_Found->second);
            module.declare(copy);
            lower_queue.push_back(cgu.fns.size() + imports.size());
            imports.push_back({*k_Owner, k_Found->second});
            return std::nullopt;
        }
    }
    return signature(*k_Found->second);
}

auto Backend::ImportBody(const Function& f, bool loopHot, size_t depth) -> bool
{
    const auto k_Unit = partition.function_units.find(&f);
    if (k_Unit == partition.function_units.end())
    {
        return false;
    }
    if (cgu.instances || k_Unit->second != cgu.unit)
    {
        cross_unit_callees.push_back(loopHot ? "*" + f.m_LinkName : f.m_LinkName);
    }
    const auto k_From = CopiedFrom(partition, f, loopHot, depth);
    if (!k_From)
    {
        return false;
    }
    if (f.m_SummarySkipped)
    {
        // P2 a4b: a copy of a body this build never checked (its unit's summary skipped it: no
        // CGU copied it last build). The build reruns without summaries; nothing is stored.
        fail_summary_stale();
        return false;
    }
    auto copy = signature(f);
    if (!f.m_Instance || partition.instances_owned)
    {
        copies.insert(&f);
        // G0.3 A3 (C5): a function another CGU defines too (visible, or an owned instance)
        // keeps that symbol for its address (FunctionPointer); its copy serves direct calls
        // under a symbol of its own. A private function has no other definition to name.
        if (f.m_Instance || CguVisible(partition, f, partition.unit_buckets[*k_From]))
        {
            copy.symbol = f.m_LinkName + k_CopySuffix;
        }
    }
    module.declare(copy);
    lower_queue.push_back(cgu.fns.size() + imports.size());
    imports.push_back({*k_From, &f});
    return true;
}

auto Backend::FunctionPointer(const std::string& name) -> Value
{
    const Callee& target = module.callee(name);
    if (!target.symbol.ends_with(k_CopySuffix))
    {
        return module.function_address(target);
    }
    // The original definition, under a registry key no link name spells.
    Callee original = target;
    original.name = std::string(1, '\x01') + "addr " + name;
    original.symbol = target.symbol.substr(0, target.symbol.size() - (sizeof k_CopySuffix - 1));
    return module.function_address(module.external(original));
}

auto Backend::TakeCrossUnitCallees() -> std::vector<std::string>
{
    auto names = std::move(cross_unit_callees);
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

auto Backend::Linkage(const Function& f) const -> std::string
{
    if (copies.contains(&f))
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
        return options.dll_export && current_unit < program.m_Units.size() &&
                       LibraryExport(program, *program.m_Units[current_unit], f)
                   ? "dllexport"
                   : "external";
    }
    if (f.m_Instance)
    {
        // D116: every CGU using a generic instance holds its own copy; the linker keeps one.
        // P2 b7 (D-P2.49): owned, its one instance shard defines it for every caller.
        if (cgu.whole_program)
        {
            return "internal";
        }
        return partition.instances_owned ? "hidden" : "linkonce_odr hidden";
    }
    return !cgu.whole_program && CguVisible(partition, f, cgu.buckets) ? "hidden" : "internal";
}
} // namespace Agni::Lowering
