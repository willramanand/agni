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
#include "lowering/AggregateProof.hpp"
#include "lowering/CopyBudget.hpp"
#include "lowering/SourcePaths.hpp"
#include "model/Ast.hpp"
#include "model/Unit.hpp"
#include "partition/CrossUnit.hpp"
#include "source/SourceFile.hpp"
#include <cstdio>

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
    const bool k_Lazy = m_Cgu.m_WholeProgram;
    for (size_t i = 0; i < m_Cgu.m_Fns.size(); ++i)
    {
        const Function& f = *m_Cgu.m_Fns[i].m_Function;
        // R6a.1: an `extern C fn` is declared on first call (ModuleBuilder::callee), so the
        // sink prints its foreign declaration only when the CGU uses it.
        if ((f.m_Test && !m_Options.m_Test) || (f.m_Bench && !m_Options.m_Bench && !m_Options.m_Test) ||
            f.m_CAbi == Function::CAbi::Extern || f.m_Builtin)
        {
            continue;
        }
        if (k_Lazy && f.m_CAbi != Function::CAbi::Export && !f.m_Test && !f.m_Bench && !f.m_PanicHook)
        {
            m_LazyPending.emplace(f.m_LinkName, i);
            continue;
        }
        m_Module.Declare(Signature(f));
        m_LowerQueue.push_back(i);
    }
    // The constants of the CGU's units (internal); imported ones are copied on first use.
    // (Instances, R4c c4, may return to a unit already seen: each unit's globals come once.)
    DefineStatics();
    for (size_t i = 0; i < m_Cgu.m_Fns.size(); ++i)
    {
        if (!state.m_UnitSources.contains(m_Cgu.m_Fns[i].m_Unit))
        {
            state.m_UnitSources.emplace(m_Cgu.m_Fns[i].m_Unit, Addr{});
            DeclareConstants(*m_Program.m_Units[m_Cgu.m_Fns[i].m_Unit]);
        }
    }
}

auto Backend::ResolveImport(DefinitionState& state, const std::string& name) -> std::optional<Callee>
{
    if (HasFailure())
    {
        return std::nullopt;
    }
    const bool k_LoopHot =
        m_Partition.m_CrossUnitInline && state.m_CurrentDepth == 0 && state.m_LoopCalls.contains(name);
    if (m_Partition.m_CrossUnitInline)
    {
        if (const auto k_Found = m_Partition.m_Functions.find(name);
            k_Found != m_Partition.m_Functions.end() && !k_Found->second->m_Builtin)
        {
            const Function& f = *k_Found->second;
            if (const auto k_From = CopiedFrom(m_Partition, f, k_LoopHot, state.m_CurrentDepth);
                k_From && state.m_Budget.Exceeded(f, *k_From, k_LoopHot, state.m_CurrentDepth))
            {
                if (m_Cgu.m_Instances || *k_From != m_Cgu.m_Unit)
                {
                    m_CrossUnitCallees.push_back(k_LoopHot ? "*" + f.m_LinkName : f.m_LinkName);
                }
                return Signature(f);
            }
        }
    }
    const size_t k_Before = m_Imports.size();
    auto resolved = ResolveCallee(name, k_LoopHot, state.m_CurrentDepth);
    if (m_Imports.size() > k_Before)
    {
        state.m_ImportDepths.resize(m_Imports.size(), state.m_CurrentDepth + 1);
        for (size_t idx = k_Before; idx < m_Imports.size(); ++idx)
        {
            state.m_Budget.Record(m_Imports[idx], k_LoopHot, state.m_CurrentDepth);
        }
    }
    return resolved;
}

void Backend::SelectSourceUnit(DefinitionState& state, size_t index)
{
    if (index != state.m_LoweredUnit)
    {
        state.m_LoweredUnit = index;
        m_CurrentUnit = index;
        m_Projections.clear();
        const auto& unit = *m_Program.m_Units[index];
        m_Source = unit.m_Source;
        const auto k_Path =
            RemapSourcePath(unit.m_RuntimePath.empty() ? m_Source->m_Path : unit.m_RuntimePath, m_Options.m_Remap);
        if (Debug())
        {
            // File per module (H1.1): directory + name, both after remapping.
            const auto k_Slash = k_Path.find_last_of("/\\");
            m_Sink.DebugFile(k_Slash == std::string::npos ? std::string(".") : k_Path.substr(0, k_Slash),
                             k_Slash == std::string::npos ? k_Path : k_Path.substr(k_Slash + 1));
        }
        // One unit per CGU (O0): `@.source`, whatever the unit's index in this program; an
        // instance from another unit (R4c c4) names its provider's path by index.
        auto& known = state.m_UnitSources[index]; // an imported body's unit is new here (P2 a3)
        if (!known)
        {
            const std::string k_SourceSymbol =
                (m_Cgu.m_StdInstances || (unit.m_ShippedStd && (m_Cgu.m_WholeProgram || index != m_Cgu.m_Unit)))
                    ? "@.source." + unit.m_Module.m_Name
                : m_Cgu.m_WholeProgram || index != m_Cgu.m_Unit ? "@.source." + std::to_string(index)
                                                                : std::string("@.source");
            known = m_Module.Global(k_SourceSymbol, "private unnamed_addr constant",
                                    m_Types.Array(k_Path.size() + 1, m_Types.I8()), Init::Bytes(k_Path));
        }
        m_SourceGlobal = known;
    }
}

void Backend::EmitDefinition(DefinitionState& state, size_t i)
{
    if (HasFailure())
    {
        return;
    }
    // A copy: lowering may import more bodies, growing `imports`.
    state.m_CurrentDepth = i < m_Cgu.m_Fns.size() ? 0 : state.m_ImportDepths[i - m_Cgu.m_Fns.size()];
    const CguFunction k_Queued = i < m_Cgu.m_Fns.size() ? m_Cgu.m_Fns[i] : m_Imports[i - m_Cgu.m_Fns.size()];
    const auto& [k_Index, k_Function] = k_Queued;
    const auto& f = *k_Function;
    const struct RestoreLoweringFn
    {
        const Function*& m_Slot;
        const Function* m_Previous;
        ~RestoreLoweringFn()
        {
            m_Slot = m_Previous;
        }
    } k_RestoreLoweringFunction{m_LoweringFn, std::exchange(m_LoweringFn, k_Function)};
    SelectSourceUnit(state, k_Index);
    m_CurrentResult = f.m_Result;
    m_CurrentFunctionName = f.m_Name.empty() ? f.m_LinkName : f.m_Name;
    const struct ClearFnName
    {
        std::string& m_Name;
        ~ClearFnName()
        {
            m_Name.clear();
        }
    } k_ClearFunctionName{m_CurrentFunctionName};
    m_OwnedTemporaryId = 0;
    m_ScratchId = 0;
    m_Locals.clear();
    m_OwnedTemporaries.clear();
    m_DeferredCalls.clear();
    m_Matches.clear();
    m_PendingTemporaries.clear();
    m_Scopes = {{}};
    m_CurrentFunction = &f;
    m_ActiveLoopIndexSymbol = -1;
    m_ProvenInBoundsContainers.clear();
    m_ProvenNoOverflowExprs.clear();
    m_ElideCurrentIncrementOverflow = false;
    m_NrvoSymbol =
        m_SafeOpt.m_Aggregate ? FindNrvoCandidate(f, Returning(LoweredResult(f)) == Passing::Indirect).m_Symbol : -1;
    if (m_SafeOpt.m_Trace && m_NrvoSymbol >= 0)
    {
        std::fprintf(stderr, "[p08-nrvo] fn=%s symbol=%d\n", m_CurrentFunctionName.c_str(), m_NrvoSymbol);
    }
    const struct ResetSafeOptFnState
    {
        Backend& m_Self;
        ~ResetSafeOptFnState()
        {
            m_Self.m_CurrentFunction = nullptr;
            m_Self.m_NrvoSymbol = -1;
            m_Self.m_ActiveLoopIndexSymbol = -1;
            m_Self.m_ProvenInBoundsContainers.clear();
            m_Self.m_ProvenNoOverflowExprs.clear();
            m_Self.m_ElideCurrentIncrementOverflow = false;
        }
    } k_ResetSafeOptFnState{*this};
    BeginFunction(f);
    if (m_Options.m_TypeFault)
    {
        // Fault injection: an i64 stored through a pointer to i32 must never print.
        m_Fn.Store(m_Fn.Integer(m_Types.I64(), "0"), m_Fn.StackSlot("%agni.fault", m_Types.I32()));
        if (m_Fn.HasError())
        {
            FailInternal(std::string(m_Fn.Error()));
            CloseFunction();
            return;
        }
    }
    if (f.m_AsyncOp)
    {
        LowerAsyncConstructor(f); // R9 step 4: the body lowers in `<f>$op.poll`
        CloseFunction();
        return;
    }
    if (f.m_AsyncBody)
    {
        LowerAsyncPoll(f);
        CloseFunction();
        return;
    }
    Statement(*f.m_Body);
    if (HasFailure())
    {
        CloseFunction();
        return;
    }
    if (!m_Fn.Ended())
    {
        CleanupFrom(0);
        if (f.m_Result.m_Name == "void" && !f.m_NeverResult)
        {
            m_Fn.Ret();
        }
        else
        {
            m_Fn.Unreachable();
        }
    }
    CloseFunction();
}

void Backend::DrainDefinitions(DefinitionState& state)
{
    const bool k_Entry = m_Cgu.m_Entry;
    if (k_Entry && !m_Options.m_AbiSymbol.empty())
    {
        // The generated C header's ABI tie (ffi/c_header.h): exported like an `export C fn`.
        m_Module.Global("@" + m_Options.m_AbiSymbol, m_Options.m_DllExport ? "dllexport constant" : "constant",
                        m_Types.I8(), Init::Integer("1"));
    }
    // Functions, then the entry point, drop glue and thunks; each of those may reach a function
    // still pending (RF1.i), so repeat until nothing new is queued. Every queue only grows.
    size_t lowered = 0;
    size_t drops = 0;
    size_t functionThunksDone = 0;
    size_t onceThunksDone = 0;
    size_t vendorDone = 0;
    bool entryDone = !k_Entry;
    while (!HasFailure())
    {
        while (lowered < m_LowerQueue.size() && !HasFailure())
        {
            EmitDefinition(state, m_LowerQueue[lowered++]);
        }
        if (HasFailure())
        {
            break;
        }
        if (!entryDone)
        {
            entryDone = true;
            state.m_CurrentDepth = 0;
            EmitEntryPoint();
            continue;
        }
        if (drops < m_DropTypes.size())
        {
            // Emitting a child helper can grow the queue.
            state.m_CurrentDepth = 0;
            const auto k_Type = m_DropTypes[drops++];
            EmitDrop(k_Type);
            continue;
        }
        if (functionThunksDone < m_FnThunkQueue.size())
        {
            state.m_CurrentDepth = 0;
            const auto k_Thunk = m_FnThunkQueue[functionThunksDone++];
            EmitPointerThunk(k_Thunk.first, k_Thunk.second);
            continue;
        }
        if (vendorDone < m_VendorQueue.size())
        {
            state.m_CurrentDepth = 0;
            const auto [k_Row, k_Immediate] = m_VendorQueue[vendorDone++];
            EmitVendorThunk(*k_Row, k_Immediate);
            continue;
        }
        if (onceThunksDone < m_OnceThunkQueue.size())
        {
            state.m_CurrentDepth = 0;
            const auto k_Thunk = m_OnceThunkQueue[onceThunksDone++];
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
    if (m_Cgu.m_Entry && m_Options.m_VerifyFault)
    {
        // Fault injection: a definition whose entry block never ends; only the LLVM verifier
        // can reject it (the builder takes it as already terminated).
        m_Module.Declare({"agni.fault", m_Types.VoidType(), {}, {}, {}});
        m_Fn.Define("internal", m_Module.LookupCallee("agni.fault"), {}, {});
        m_Fn.SetEnded(true);
        CloseFunction();
    }
    if (m_Options.m_FatalFault)
    {
        // Fault injection (D24): an AArch64-only intrinsic the verifier accepts and x86
        // instruction selection cannot select, so LLVM reports a fatal error during emission.
        m_Module.Declare({"agni.fault.fatal", m_Types.VoidType(), {}, {}, {}});
        m_Fn.Define("internal", m_Module.LookupCallee("agni.fault.fatal"), {}, {});
        const auto k_Pointer = m_Types.Ptr();
        const auto& irg = m_Module.Intrinsic({"llvm.aarch64.irg", k_Pointer, {k_Pointer, m_Types.I64()}, {{}, {}}, {}});
        m_Fn.Call(irg, {m_Fn.Poison(k_Pointer), m_Fn.Integer(m_Types.I64(), "0")});
        m_Fn.Ret();
        CloseFunction();
    }
}

void Backend::EmitDefinitions()
{
    DefinitionState state(m_Partition);
    DeclareInputs(state);
    if (m_Partition.m_CrossUnitInline)
    {
        state.m_LoopCalls = CollectLoopCalled(m_Cgu);
    }

    // Only the definition queue resolves imports against its live counters.
    // Restore the original callback before the borrowed state goes away.
    const struct RestoreResolver
    {
        ModuleBuilder& m_Builder;
        decltype(ModuleBuilder::m_Resolve) m_Previous;
        ~RestoreResolver()
        {
            m_Builder.m_Resolve = std::move(m_Previous);
        }
    } k_Restore{m_Module, std::move(m_Module.m_Resolve)};
    m_Module.m_Resolve = [this, &state](const std::string& name)
    {
        return ResolveImport(state, name);
    };

    DrainDefinitions(state);
    if (!HasFailure())
    {
        EmitFaults();
    }
}
} // namespace Agni::Lowering
