#include "lowering/Backend.hpp"
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "ir/Builder.hpp"
#include "ir/Sink.hpp"
#include "lowering/api/Options.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "partition/Partition.hpp"
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include "lowering/CopyBudget.hpp"
#include "lowering/SourcePaths.hpp"
#include "model/Ast.hpp"
#include "model/Unit.hpp"
#include "partition/CrossUnit.hpp"
#include "source/SourceFile.hpp"

namespace Agni::Lowering
{
// Lives only while draining one CGU. Queued imports can grow during any
// definition, so depths and source globals are keyed by stable indices.
struct Backend::DefinitionState
{
    explicit DefinitionState(const Partition& partition) : m_Budget(partition)
    {
    }
    CopyBudget m_Budget;
    std::unordered_map<size_t, Addr> m_UnitSources;
    std::unordered_set<std::string> m_LoopCalls;
    std::vector<size_t> m_ImportDepths;
    size_t m_LoweredUnit = SIZE_MAX;
    size_t m_CurrentDepth = 0;
};

void Backend::DeclareInputs(DefinitionState& state)
{
    // The CGU's own signatures first, so calls and drop helpers find their callee before its
    // definition; any other callee is declared on first call (ModuleBuilder::resolve).
    // RF1.i (D-C376): in the whole-program CGU only the roots (exports, tests under --test) are
    // queued up front; main, the vtables, drop glue and every call reach the rest through
    // ModuleBuilder::callee, so a function nothing reaches (most of a C binding's wrappers) is
    // never lowered. LLVM would drop those internal definitions at O2 anyway; skipping them
    // saves their lowering, verification and optimization time.
    const bool k_Lazy = cgu.whole_program;
    for (size_t i = 0; i < cgu.fns.size(); ++i)
    {
        const Function& f = *cgu.fns[i].function;
        // R6a.1: an `extern C fn` is declared on first call (ModuleBuilder::callee), so the
        // sink prints its foreign declaration only when the CGU uses it.
        if ((f.m_Test && !options.test) || (f.m_Bench && !options.bench && !options.test) ||
            f.m_CAbi == Function::CAbi::Extern || f.m_Builtin)
        {
            continue;
        }
        if (k_Lazy && f.m_CAbi != Function::CAbi::Export && !f.m_Test && !f.m_Bench && !f.m_PanicHook)
        {
            lazy_pending.emplace(f.m_LinkName, i);
            continue;
        }
        module.declare(signature(f));
        lower_queue.push_back(i);
    }
    // The constants of the CGU's units (internal); imported ones are copied on first use.
    // (Instances, R4c c4, may return to a unit already seen: each unit's globals come once.)
    define_statics();
    for (size_t i = 0; i < cgu.fns.size(); ++i)
    {
        if (!state.m_UnitSources.contains(cgu.fns[i].unit))
        {
            state.m_UnitSources.emplace(cgu.fns[i].unit, Addr{});
            declare_constants(*program.m_Units[cgu.fns[i].unit]);
        }
    }
}

auto Backend::ResolveImport(DefinitionState& state, const std::string& name) -> std::optional<Callee>
{
    if (has_failure())
    {
        return std::nullopt;
    }
    const bool k_LoopHot = partition.cross_unit_inline && state.m_CurrentDepth == 0 && state.m_LoopCalls.contains(name);
    if (partition.cross_unit_inline)
    {
        if (const auto k_Found = partition.functions.find(name);
            k_Found != partition.functions.end() && !k_Found->second->m_Builtin)
        {
            const Function& f = *k_Found->second;
            if (const auto k_From = CopiedFrom(partition, f, k_LoopHot, state.m_CurrentDepth);
                k_From && state.m_Budget.Exceeded(f, *k_From, k_LoopHot, state.m_CurrentDepth))
            {
                if (cgu.instances || *k_From != cgu.unit)
                {
                    cross_unit_callees.push_back(k_LoopHot ? "*" + f.m_LinkName : f.m_LinkName);
                }
                return signature(f);
            }
        }
    }
    const size_t k_Before = imports.size();
    auto resolved = ResolveCallee(name, k_LoopHot, state.m_CurrentDepth);
    if (imports.size() > k_Before)
    {
        state.m_ImportDepths.resize(imports.size(), state.m_CurrentDepth + 1);
        for (size_t idx = k_Before; idx < imports.size(); ++idx)
        {
            state.m_Budget.Record(imports[idx], k_LoopHot, state.m_CurrentDepth);
        }
    }
    return resolved;
}

void Backend::SelectSourceUnit(DefinitionState& state, size_t index)
{
    if (index != state.m_LoweredUnit)
    {
        state.m_LoweredUnit = index;
        current_unit = index;
        projections.clear();
        const auto& unit = *program.m_Units[index];
        source = unit.m_Source;
        const auto k_Path =
            RemapSourcePath(unit.m_RuntimePath.empty() ? source->m_Path : unit.m_RuntimePath, options.remap);
        if (debug())
        {
            // File per module (H1.1): directory + name, both after remapping.
            const auto k_Slash = k_Path.find_last_of("/\\");
            sink.debug_file(k_Slash == std::string::npos ? std::string(".") : k_Path.substr(0, k_Slash),
                            k_Slash == std::string::npos ? k_Path : k_Path.substr(k_Slash + 1));
        }
        // One unit per CGU (O0): `@.source`, whatever the unit's index in this program; an
        // instance from another unit (R4c c4) names its provider's path by index.
        auto& known = state.m_UnitSources[index]; // an imported body's unit is new here (P2 a3)
        if (!known)
        {
            const std::string k_SourceSymbol =
                (cgu.std_instances || (unit.m_ShippedStd && (cgu.whole_program || index != cgu.unit)))
                    ? "@.source." + unit.m_Module.m_Name
                : cgu.whole_program || index != cgu.unit ? "@.source." + std::to_string(index)
                                                         : std::string("@.source");
            known = module.global(k_SourceSymbol, "private unnamed_addr constant",
                                  types.array(k_Path.size() + 1, types.i8()), Init::bytes(k_Path));
        }
        source_global = known;
    }
}

void Backend::EmitDefinition(DefinitionState& state, size_t i)
{
    if (has_failure())
    {
        return;
    }
    // A copy: lowering may import more bodies, growing `imports`.
    state.m_CurrentDepth = i < cgu.fns.size() ? 0 : state.m_ImportDepths[i - cgu.fns.size()];
    const CguFunction k_Queued = i < cgu.fns.size() ? cgu.fns[i] : imports[i - cgu.fns.size()];
    const auto& [index, function] = k_Queued;
    const auto& f = *function;
    struct RestoreLoweringFn
    {
        const Function*& m_Slot;
        const Function* m_Previous;
        ~RestoreLoweringFn()
        {
            m_Slot = m_Previous;
        }
    } restoreLoweringFunction{lowering_fn, std::exchange(lowering_fn, function)};
    SelectSourceUnit(state, index);
    current_result = f.m_Result;
    current_function_name = f.m_Name.empty() ? f.m_LinkName : f.m_Name;
    struct ClearFnName
    {
        std::string& m_Name;
        ~ClearFnName()
        {
            m_Name.clear();
        }
    } clearFunctionName{current_function_name};
    owned_temporary_id = 0;
    scratch_id = 0;
    locals.clear();
    owned_temporaries.clear();
    deferred_calls.clear();
    matches.clear();
    pending_temporaries.clear();
    scopes = {{}};
    begin_function(f);
    if (options.type_fault)
    {
        // Fault injection: an i64 stored through a pointer to i32 must never print.
        fn.store(fn.integer(types.i64(), "0"), fn.stack_slot("%crux.fault", types.i32()));
        if (fn.has_error())
        {
            fail_internal(std::string(fn.error()));
            close_function();
            return;
        }
    }
    if (f.m_AsyncOp)
    {
        lower_async_constructor(f); // R9 step 4: the body lowers in `<f>$op.poll`
        close_function();
        return;
    }
    if (f.m_AsyncBody)
    {
        lower_async_poll(f);
        close_function();
        return;
    }
    statement(*f.m_Body);
    if (has_failure())
    {
        close_function();
        return;
    }
    if (!fn.ended())
    {
        cleanup_from(0);
        if (f.m_Result.m_Name == "void" && !f.m_NeverResult)
        {
            fn.ret();
        }
        else
        {
            fn.unreachable();
        }
    }
    close_function();
}

void Backend::DrainDefinitions(DefinitionState& state)
{
    const bool k_Entry = cgu.entry;
    if (k_Entry && !options.abi_symbol.empty())
    {
        // The generated C header's ABI tie (ffi/c_header.h): exported like an `export C fn`.
        module.global("@" + options.abi_symbol, options.dll_export ? "dllexport constant" : "constant", types.i8(),
                      Init::integer("1"));
    }
    // Functions, then the entry point, drop glue and thunks; each of those may reach a function
    // still pending (RF1.i), so repeat until nothing new is queued. Every queue only grows.
    size_t lowered = 0;
    size_t drops = 0;
    size_t functionThunksDone = 0;
    size_t onceThunksDone = 0;
    size_t vendorDone = 0;
    bool entryDone = !k_Entry;
    while (!has_failure())
    {
        while (lowered < lower_queue.size() && !has_failure())
        {
            EmitDefinition(state, lower_queue[lowered++]);
        }
        if (has_failure())
        {
            break;
        }
        if (!entryDone)
        {
            entryDone = true;
            state.m_CurrentDepth = 0;
            emit_entry_point();
            continue;
        }
        if (drops < drop_types.size())
        {
            // Emitting a child helper can grow the queue.
            state.m_CurrentDepth = 0;
            auto type = drop_types[drops++];
            EmitDrop(type);
            continue;
        }
        if (functionThunksDone < fn_thunk_queue.size())
        {
            state.m_CurrentDepth = 0;
            const auto k_Thunk = fn_thunk_queue[functionThunksDone++];
            EmitPointerThunk(k_Thunk.first, k_Thunk.second);
            continue;
        }
        if (vendorDone < vendor_queue.size())
        {
            state.m_CurrentDepth = 0;
            const auto [row, immediate] = vendor_queue[vendorDone++];
            emit_vendor_thunk(*row, immediate);
            continue;
        }
        if (onceThunksDone < once_thunk_queue.size())
        {
            state.m_CurrentDepth = 0;
            const auto k_Thunk = once_thunk_queue[onceThunksDone++];
            EmitOnceThunk(k_Thunk);
            continue;
        }
        break;
    }
}

void Backend::EmitFaults()
{
    // ir-verify goes to the entry CGU only; llvm-fatal to whichever CGU the driver set it for
    // (the entry CGU unless AGNI_INTERNAL_IR_FAULT_CGU names another, P1c 13).
    if (cgu.entry && options.verify_fault)
    {
        // Fault injection: a definition whose entry block never ends; only the LLVM verifier
        // can reject it (the builder takes it as already terminated).
        module.declare({"crux.fault", types.void_type(), {}, {}, {}});
        fn.define("internal", module.callee("crux.fault"), {}, {});
        fn.set_ended(true);
        close_function();
    }
    if (options.fatal_fault)
    {
        // Fault injection (D24): an AArch64-only intrinsic the verifier accepts and x86
        // instruction selection cannot select, so LLVM reports a fatal error during emission.
        module.declare({"crux.fault.fatal", types.void_type(), {}, {}, {}});
        fn.define("internal", module.callee("crux.fault.fatal"), {}, {});
        const auto k_Pointer = types.ptr();
        const auto& irg = module.intrinsic({"llvm.aarch64.irg", k_Pointer, {k_Pointer, types.i64()}, {{}, {}}, {}});
        fn.call(irg, {fn.poison(k_Pointer), fn.integer(types.i64(), "0")});
        fn.ret();
        close_function();
    }
}

void Backend::EmitDefinitions()
{
    DefinitionState state(partition);
    DeclareInputs(state);
    if (partition.cross_unit_inline)
    {
        state.m_LoopCalls = CollectLoopCalled(cgu);
    }

    // Only the definition queue resolves imports against its live counters.
    // Restore the original callback before the borrowed state goes away.
    struct RestoreResolver
    {
        ModuleBuilder& m_Builder;
        decltype(ModuleBuilder::resolve) m_Previous;
        ~RestoreResolver()
        {
            m_Builder.resolve = std::move(m_Previous);
        }
    } restore{module, std::move(module.resolve)};
    module.resolve = [this, &state](const std::string& name)
    {
        return ResolveImport(state, name);
    };

    DrainDefinitions(state);
    if (!has_failure())
    {
        EmitFaults();
    }
}
} // namespace Agni::Lowering
