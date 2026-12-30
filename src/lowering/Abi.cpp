#include "ir/ArrayPassing.hpp"
#include "ir/DataLayout.hpp"
#include "ir/OperandText.hpp"
#include "lowering/api/Options.hpp"
#include "lowering/AggregateProof.hpp"
#include "lowering/Backend.hpp"
#include "lowering/LoopProof.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/Projection.hpp"
#include "model/StorageLayout.hpp"
#include "model/TestFilter.hpp"
#include "model/Type.hpp"
#include "partition/CrossUnit.hpp"
#include "partition/QueryIndex.hpp"
#include "Target.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Lowering
{
namespace
{
auto LayoutAttributes(std::vector<Attribute> kinds, const struct StorageLayout& layout) -> Attributes
{
    Attributes attributes{std::move(kinds)};
    if (layout.m_Align > 1)
    {
        attributes.m_Align = layout.m_Align;
    }
    if (layout.m_Size > 0)
    {
        attributes.m_Dereferenceable = layout.m_Size;
    }
    return attributes;
}
auto ReferentLayout(const Program& program, const Type& element) -> struct StorageLayout
{
    if (element.m_Form == Type::Form::Named && !element.m_Args && program.m_Structures)
    {
        if (const auto k_Found = program.m_Structures->find(element.m_Name.Str());
            k_Found != program.m_Structures->end() && k_Found->second->m_COpaque)
        {
            return {};
        }
    }
    return ComputeStorageLayout(program, element);
} auto BodyCallsLink(const Stmt& root, std::string_view targetLink) -> bool
{
    std::vector<const Stmt*> stmts;
    std::vector<const Expr*> exprs;
    stmts.push_back(&root);
    while (!stmts.empty())
    {
        const Stmt* st = stmts.back();
        stmts.pop_back();
        if (st->m_Init)
        {
            stmts.push_back(st->m_Init.Get());
        }
        if (st->m_Increment)
        {
            stmts.push_back(st->m_Increment.Get());
        }
        if (st->m_Body)
        {
            stmts.push_back(st->m_Body.Get());
        }
        if (st->m_Otherwise)
        {
            stmts.push_back(st->m_Otherwise.Get());
        }
        for (const auto& child : st->m_Statements)
        {
            if (child)
            {
                stmts.push_back(child.Get());
            }
        }
        if (st->m_Condition)
        {
            exprs.push_back(st->m_Condition.Get());
        }
        if (st->m_Place)
        {
            exprs.push_back(st->m_Place.Get());
        }
        if (st->m_Expr)
        {
            exprs.push_back(st->m_Expr.Get());
        }
        while (!exprs.empty())
        {
            const Expr* e = exprs.back();
            exprs.pop_back();
            if (e->m_Kind == Expr::Kind::Call && e->m_LinkName.Str() == targetLink)
            {
                return true;
            }
            for (const auto& arg : e->m_Args)
            {
                if (arg)
                {
                    exprs.push_back(arg.Get());
                }
            }
            for (const auto& arm : e->m_Arms)
            {
                if (!arm)
                {
                    continue;
                }
                if (arm->m_Guard)
                {
                    exprs.push_back(arm->m_Guard.Get());
                }
                if (arm->m_Expr)
                {
                    exprs.push_back(arm->m_Expr.Get());
                }
                if (arm->m_Body)
                {
                    stmts.push_back(arm->m_Body.Get());
                }
            }
        }
    }
    return false;
}
auto CalledByInlineFunctionLegacy(const Partition& partition, const Function& closure) -> bool
{
    if (!closure.m_Closure || !closure.m_InlineHint.empty() || closure.m_LinkName.empty())
    {
        return false;
    }
    const auto k_InlineCaller = [&](const Function* caller)
    {
        return caller && (caller->m_InlineHint == "inline" || caller->m_InlineHint == "always") && caller->m_Body &&
               BodyCallsLink(*caller->m_Body, closure.m_LinkName);
    };
    for (const auto& inst : partition.m_Instances)
    {
        if (k_InlineCaller(inst.get()))
        {
            return true;
        }
    }
    for (const auto& entry : partition.m_Functions)
    {
        if (k_InlineCaller(entry.second))
        {
            return true;
        }
    }
    return false;
}
auto CalledByInlineFunction(const Partition& partition, const Function& closure) -> bool
{
    if (!closure.m_Closure || !closure.m_InlineHint.empty() || closure.m_LinkName.empty())
    {
        return false;
    }
    if (partition.m_QueryIndex && partition.m_QueryIndex->m_Mode != QueryIndexMode::Off)
    {
        const auto& index = *partition.m_QueryIndex;
        if (index.m_CollectStats)
        {
            index.m_InlineCallerQueries.fetch_add(1, std::memory_order_relaxed);
        }
        const bool k_Indexed = index.IsCalledByInline(closure.m_LinkName);
        if (index.m_Mode == QueryIndexMode::Verify)
        {
            const bool k_Legacy = CalledByInlineFunctionLegacy(partition, closure);
            if (k_Indexed != k_Legacy)
            {
                std::fprintf(stderr,
                             "internal error: QueryIndex mismatch for CalledByInlineFunction(%s): "
                             "indexed=%d legacy=%d\n",
                             closure.m_LinkName.c_str(), static_cast<int>(k_Indexed), static_cast<int>(k_Legacy));
                std::abort();
            }
            return k_Indexed;
        }
        if (index.m_CollectStats)
        {
            index.m_InlineAstWalksAvoided.fetch_add(1, std::memory_order_relaxed);
        }
        return k_Indexed;
    }
    if (partition.m_QueryIndex && partition.m_QueryIndex->m_CollectStats)
    {
        partition.m_QueryIndex->m_FallbackQueries.fetch_add(1, std::memory_order_relaxed);
    }
    return CalledByInlineFunctionLegacy(partition, closure);
}
} // namespace

auto Backend::ClassifyPassing(const Type& type) const -> Backend::Passing
{
    if (!Memory(type))
    {
        // Wide SIMD vectors (>16 bytes) and distinct wrappers over them (e.g. M256/M512)
        // cross Agni call boundaries indirectly (pointee + sret) so callers and callees with
        // differing `@codegen::target_feature` sets share one register-independent ABI.
        return ContainsArray(m_Program, type) ? Passing::Indirect : Passing::Scalar;
    }
    if (type.m_Form == Type::Form::Named && !type.m_Element)
    {
        const std::string_view k_Key = type.m_Name.Str();
        if (const auto k_It = m_PassingNamedCache.find(k_Key); k_It != m_PassingNamedCache.end())
        {
            return static_cast<Passing>(k_It->second);
        }
        const Passing k_Res =
            !ContainsArray(m_Program, type) && ComputeStorageLayout(m_Program, type).m_Size <= k_DirectLimit
                ? Passing::Direct
                : Passing::Indirect;
        m_PassingNamedCache.emplace(std::string(k_Key), static_cast<uint8_t>(k_Res));
        return k_Res;
    }
    return !ContainsArray(m_Program, type) && ComputeStorageLayout(m_Program, type).m_Size <= k_DirectLimit
               ? Passing::Direct
               : Passing::Indirect;
}
auto Backend::Returning(const Type& type) -> Backend::Passing
{
    const auto k_How = ClassifyPassing(type);
    if (k_How != Passing::Direct)
    {
        return k_How;
    }
    // D47: count 8-byte register words, not leaves: an i128 leaf takes two.
    // FR-633: x86-64 has only 2 XMM return registers (XMM0/XMM1); >2 floating/vector
    // leaves spill onto x87 ST0/ST1, where LLVM tail-call optimization leaks the x87 stack
    // when a caller projects only the first field. Demote >2 FP leaves to sret.
    size_t words = 0;
    size_t fpLeaves = 0;
    for (const auto& leaf : m_Types.Leaves(Ir(type)))
    {
        words += std::max<uint64_t>(1, (m_Types.AllocSize(leaf.m_Type) + 7) / 8);
        const auto k_Kind = leaf.m_Type->m_Kind;
        if (k_Kind == IrTypeNode::Kind::Float || k_Kind == IrTypeNode::Kind::Double ||
            k_Kind == IrTypeNode::Kind::Half || k_Kind == IrTypeNode::Kind::BFloat ||
            k_Kind == IrTypeNode::Kind::Vector)
        {
            ++fpLeaves;
        }
    }
    return (words > k_DirectResultLeaves || fpLeaves > k_DirectFloatResultLeaves) ? Passing::Indirect : k_How;
}
// The IR signature of `f`: an Indirect result becomes a leading sret pointer, an Indirect
// parameter a pointer to the caller's copy. Computes types only; prints nothing.
auto Backend::Signature(const Function& f) -> Callee
{
    if (f.m_CAbi != Function::CAbi::None)
    {
        return CSignature(f); // R6a.1: the C convention lives apart (c_abi.cpp)
    }
    const auto& returned = LoweredResult(f);
    const auto k_Result = Returning(returned);
    Callee callee{f.m_LinkName,
                  k_Result == Passing::Indirect ? m_Types.VoidType()
                  : k_Result == Passing::Direct ? m_Types.Flat(Ir(returned))
                                                : Ir(returned),
                  {},
                  {},
                  k_Result == Passing::Indirect ? Ir(returned) : IrType()};
    if (callee.m_Result == m_Types.I1())
    {
        callee.m_ResultAttributes = {{Attribute::ZeroExt}};
    }
    if (m_SafeOpt.m_Attrs && k_Result == Passing::Scalar && callee.m_Result != m_Types.VoidType() &&
        callee.m_Result->m_Kind != IrTypeNode::Kind::Struct && callee.m_Result->m_Kind != IrTypeNode::Kind::Array)
    {
        callee.m_ResultAttributes.m_Kinds.push_back(Attribute::NoUndef);
    }
    if (k_Result == Passing::Indirect)
    {
        callee.m_SretAttributes =
            LayoutAttributes({Attribute::NonNull, Attribute::NoUndef}, ComputeStorageLayout(m_Program, returned));
    }
    const auto k_Add = [&](IrType type, IrType pointee, Attributes attributes)
    {
        const bool k_Boolean = type == m_Types.I1();
        callee.m_Params.push_back(k_Boolean ? m_Types.I8() : type);
        callee.m_Pointees.push_back(pointee);
        if (k_Boolean)
        {
            attributes.m_Kinds.push_back(Attribute::ZeroExt);
        }
        callee.m_ParamAttributes.push_back(std::move(attributes));
    };
    for (const auto& p : f.m_Parameters)
    {
        const auto k_How = ClassifyPassing(p.m_Type);
        if (k_How == Passing::Direct)
        {
            for (const auto& leaf : m_Types.Leaves(Ir(p.m_Type)))
            {
                k_Add(leaf.m_Type, IrType(), {});
            }
            continue;
        }
        if (k_How == Passing::Indirect)
        {
            std::vector<Attribute> kinds;
            if (m_SafeOpt.m_Aggregate && f.m_Body != nullptr && !p.m_Type.ContainsInteriorMut())
            {
                const bool k_Written = p.m_MutableBinding || p.m_Type.NeedsCleanup();
                kinds.push_back(Attribute::NoAlias);
                if (!k_Written)
                {
                    kinds.push_back(Attribute::ReadOnly);
                    if (!p.m_RawAddress)
                    {
                        kinds.push_back(Attribute::CapturesNone);
                    }
                }
            }
            kinds.push_back(Attribute::NonNull);
            kinds.push_back(Attribute::NoUndef);
            k_Add(m_Types.Ptr(), Ir(p.m_Type),
                  LayoutAttributes(std::move(kinds), ComputeStorageLayout(m_Program, p.m_Type)));
            continue;
        }
        if (p.m_Type.Slice())
        {
            const auto& elem = *p.m_Type.m_Element->m_Element;
            const auto k_ElemLayout = ReferentLayout(m_Program, elem);
            std::vector<Attribute> ptrKinds;
            if (p.m_Type.m_Form == Type::Form::MutableReference)
            {
                ptrKinds = {Attribute::NoAlias, Attribute::NoUndef};
            }
            else if (!elem.ContainsInteriorMut())
            {
                ptrKinds = {Attribute::NoAlias, Attribute::ReadOnly, Attribute::NoUndef};
            }
            else
            {
                ptrKinds = {Attribute::NoUndef};
            }
            if (m_SafeOpt.m_Attrs && f.m_Body != nullptr && !p.m_RawAddress && IsNonEscapingRefParam(f, p.m_Symbol))
            {
                ptrKinds.push_back(Attribute::CapturesNone);
            }
            Attributes ptrAttrs{std::move(ptrKinds)};
            if (k_ElemLayout.m_Align > 1)
            {
                ptrAttrs.m_Align = k_ElemLayout.m_Align;
            }
            k_Add(m_Types.Ptr(), IrType(), std::move(ptrAttrs));
            k_Add(m_Types.I64(), IrType(), Attributes{{Attribute::NoUndef}});
            continue;
        }
        Attributes attributes;
        if (p.m_Type.Reference() && !p.m_Type.InterfaceReference() && !p.m_Type.Slice())
        {
            std::vector<Attribute> kinds;
            if (p.m_Type.m_Form == Type::Form::MutableReference)
            {
                kinds = {Attribute::NoAlias, Attribute::NonNull, Attribute::NoUndef};
            }
            else if (!p.m_Type.m_Element->ContainsInteriorMut())
            {
                kinds = {Attribute::NoAlias, Attribute::ReadOnly, Attribute::NonNull, Attribute::NoUndef};
            }
            else
            {
                kinds = {Attribute::NonNull, Attribute::NoUndef};
            }
            if (m_SafeOpt.m_Attrs && f.m_Body != nullptr && !p.m_RawAddress && IsNonEscapingRefParam(f, p.m_Symbol))
            {
                kinds.push_back(Attribute::CapturesNone);
            }
            attributes = LayoutAttributes(std::move(kinds), ReferentLayout(m_Program, *p.m_Type.m_Element));
        }
        else if (m_SafeOpt.m_Attrs)
        {
            const auto k_ParamIr = Ir(p.m_Type);
            if (k_ParamIr->m_Kind != IrTypeNode::Kind::Struct && k_ParamIr->m_Kind != IrTypeNode::Kind::Array)
            {
                attributes.m_Kinds.push_back(Attribute::NoUndef);
            }
        }
        k_Add(Ir(p.m_Type), IrType(), std::move(attributes));
    }
    return callee;
}
auto Backend::WidenBool(const Value& value) -> Value
{
    if (const auto k_Known = m_Fn.KnownBool(value))
    {
        return m_Fn.Integer(m_Types.I8(), *k_Known ? "1" : "0");
    }
    return m_Fn.Cast(CastOp::Zext, value, m_Types.I8());
}
void Backend::BeginFunction(const Function& f)
{
    const auto& returned = LoweredResult(f);
    const auto k_Result = Returning(returned);
    m_PartialMoves = &f.m_PartialMoves;
    // R6a.6: a C fn's records / Win64 i128 follow its CPass rows, not the native rule.
    const auto& own = m_Module.LookupCallee(f.m_LinkName);
    const auto k_CHow = [&](size_t i)
    {
        return own.m_CAbi ? own.m_CParams[i].m_Kind : CPass::Kind::Scalar;
    };
    std::vector<Parameter> parameters;
    for (size_t i = 0; i < f.m_Parameters.size(); ++i)
    {
        const auto& p = f.m_Parameters[i];
        if (k_CHow(i) == CPass::Kind::Coerce)
        {
            parameters.push_back({{}, "%arg" + std::to_string(i)});
            if (own.m_CParams[i].m_CoerceHi)
            {
                parameters.push_back({{}, "%arg" + std::to_string(i) + ".hi"});
            }
            continue;
        }
        if (k_CHow(i) == CPass::Kind::Indirect)
        {
            parameters.push_back({{}, SlotName(p.m_Symbol)});
            continue;
        }
        // An Indirect parameter is the caller's fresh copy: the callee uses it as its slot. Only
        // assignment through a `var` binding or a drop writes it, and no reference to a local
        // outlives the call, so an immutable one without cleanup is readonly and not captured.
        // `&raw` of the parameter (catalogue A23) can carry its address past the call: then it
        // stays readonly (a write through `cast_mut` is UB, D586) but is not `captures(none)`.
        // GE.1b (spec 12 Atomics rule 6): a type holding an InteriorMut is written through `&`
        // (`Cell.set` on the parameter), so its slot gets no `noalias` / `readonly` promise.
        const auto k_How = ClassifyPassing(p.m_Type);
        if (k_How == Passing::Indirect &&
            (p.m_Type.ContainsInteriorMut() || (m_SafeOpt.m_Aggregate && f.m_Body != nullptr)))
        {
            parameters.push_back({{}, SlotName(p.m_Symbol)});
        }
        else if (k_How == Passing::Indirect)
        {
            const bool k_Written = p.m_MutableBinding || p.m_Type.NeedsCleanup();
            Attributes kept = k_Written ? Attributes{{Attribute::NoAlias}}
                              : p.m_RawAddress
                                  ? Attributes{{Attribute::NoAlias, Attribute::ReadOnly}}
                                  : Attributes{{Attribute::NoAlias, Attribute::ReadOnly, Attribute::CapturesNone}};
            parameters.push_back({std::move(kept), SlotName(p.m_Symbol)});
        }
        else if (k_How == Passing::Direct)
        {
            const auto k_Count = m_Types.Leaves(Ir(p.m_Type)).size();
            for (size_t j = 0; j < k_Count; ++j)
            {
                parameters.push_back({{}, "%arg" + std::to_string(i) + "." + std::to_string(j)});
            }
        }
        else if (!own.m_CAbi && p.m_Type.Slice())
        {
            parameters.push_back({{}, "%arg" + std::to_string(i) + ".0"});
            parameters.push_back({{}, "%arg" + std::to_string(i) + ".1"});
        }
        else
        {
            parameters.push_back({{}, "%arg" + std::to_string(i)});
        }
    }
    Attributes attributes;
    if (f.m_InlineHint == "noinline")
    {
        attributes.m_Kinds.push_back(Attribute::NoInline);
    }
    else if (f.m_InlineHint == "always" ||
             (f.m_InlineHint == "inline" && (f.m_Closure || IsClosureSpecialized(m_Partition, f))) ||
             (f.m_Closure && f.m_InlineHint.empty() && CalledByInlineFunction(m_Partition, f)))
    {
        attributes.m_Kinds.push_back(Attribute::AlwaysInline);
    }
    else if (f.m_InlineHint == "inline" ||
             (m_Partition.m_CrossUnitInline &&
              FunctionSourceBytes(f) <= m_Partition.m_CrossUnitBudget.m_StdCalleeMaxBytes &&
              (f.m_Closure || IsClosureSpecialized(m_Partition, f))))
    {
        attributes.m_Kinds.push_back(Attribute::InlineHint);
    }
    if (f.m_NeverResult)
    {
        attributes.m_Kinds.push_back(Attribute::NoReturn);
    }
    if (m_SafeOpt.m_Attrs && !own.m_CAbi)
    {
        attributes.m_Kinds.push_back(Attribute::NoUnwind);
    }
    if (!f.m_TargetFeatures.empty())
    {
        attributes.m_Strings.emplace_back("target-features",
                                          LlvmFunctionFeatures(m_Program.m_Build, f.m_TargetFeatures));
    }
    // Large frames (arrays) must touch each guard page: Windows uses __chkstk; other
    // targets need explicit probes so a frame cannot skip past the stack guard.
    if (std::string_view{m_Program.m_Target->m_Os} != "windows")
    {
        attributes.m_Strings.emplace_back("probe-stack", "inline-asm");
    }
    const auto& callee = m_Module.LookupCallee(f.m_LinkName);
    m_Fn.Define(Linkage(f), callee, parameters, attributes);
    if (Debug())
    {
        // Before the parameter stores, so they carry the declaration's position (H1.1).
        // H1.2c (D293): the real signature at full; `lines` keeps the empty subroutine type.
        DebugSignature signature;
        if (m_Options.m_Debug == LoweringOptions::Debug::Full)
        {
            signature.push_back(
                returned.m_Name == "void" && returned.m_Form == Type::Form::Named ? nullptr : DebugType(returned));
            for (const auto& p : f.m_Parameters)
            {
                signature.push_back(DebugType(p.m_Type));
            }
        }
        m_Sink.DebugFunction(f.m_Name, f.m_LinkName, m_Source->Position(f.m_Span.m_Start).first, signature);
        LocateAt(f.m_Span.m_Start);
    }
    m_ResultSlot = {};
    m_CurrentReturnType = returned;
    m_CResult = callee.m_CAbi ? callee.m_CResult : CPass{};
    m_ResultIndirect = callee.m_CAbi ? m_CResult.m_Kind == CPass::Kind::Indirect : k_Result == Passing::Indirect;
    if (m_ResultIndirect)
    {
        m_ResultSlot = m_Fn.ParamAddr("%ret", callee.m_Sret);
    }
    else if (callee.m_CAbi ? m_CResult.m_Kind == CPass::Kind::Coerce : k_Result == Passing::Direct)
    {
        m_ResultSlot = m_Fn.StackSlot("%retslot", Ir(returned));
    }
    for (size_t i = 0; i < f.m_Parameters.size(); ++i)
    {
        const auto& p = f.m_Parameters[i];
        auto& local = m_Locals[p.m_Symbol];
        const auto k_How = ClassifyPassing(p.m_Type);
        if (k_CHow(i) == CPass::Kind::Coerce)
        {
            // The record's bytes arrive as one integer: spilled into its own slot.
            local.m_Slot = m_Fn.StackSlot(SlotName(p.m_Symbol), Ir(p.m_Type));
            const auto& howC = callee.m_CParams[i];
            const auto k_Lo = m_Fn.Argument("%arg" + std::to_string(i));
            if (howC.m_CoerceHi)
            {
                const auto k_Hi = m_Fn.Argument("%arg" + std::to_string(i) + ".hi");
                CStoreParts(howC, k_Lo, &k_Hi, local.m_Slot);
            }
            else
            {
                CStoreParts(howC, k_Lo, nullptr, local.m_Slot);
            }
        }
        else if (k_CHow(i) == CPass::Kind::Indirect || k_How == Passing::Indirect)
        {
            // The caller's copy is the slot (a C fn's scalars are never native Indirect).
            local.m_Slot = m_Fn.ParamAddr(SlotName(p.m_Symbol), Ir(p.m_Type));
        }
        else if (k_How == Passing::Direct)
        {
            // One scalar parameter per leaf, stored straight into the slot.
            local.m_Slot = m_Fn.StackSlot(SlotName(p.m_Symbol), Ir(p.m_Type));
            const auto& leaves = m_Types.Leaves(Ir(p.m_Type));
            for (size_t j = 0; j < leaves.size(); ++j)
            {
                // A bool leaf arrives as `i8` (signature()).
                auto arg = m_Fn.Argument("%arg" + std::to_string(i) + "." + std::to_string(j));
                if (leaves[j].m_Type == m_Types.I1())
                {
                    arg = m_Fn.Cast(CastOp::Trunc, arg, m_Types.I1());
                }
                m_Fn.Store(arg, m_Fn.At(local.m_Slot, leaves[j].m_Path));
            }
        }
        else if (!callee.m_CAbi && p.m_Type.Slice())
        {
            local.m_Slot = m_Fn.StackSlot(SlotName(p.m_Symbol), Ir(p.m_Type));
            m_Fn.Store(m_Fn.Argument("%arg" + std::to_string(i) + ".0"), m_Fn.Field(local.m_Slot, 0));
            m_Fn.Store(m_Fn.Argument("%arg" + std::to_string(i) + ".1"), m_Fn.Field(local.m_Slot, 1));
        }
        else if (Ir(p.m_Type) == m_Types.I1())
        {
            // A widened bool: back to `i1` in the body, before the slot store.
            local.m_Slot = m_Fn.StackSlot(SlotName(p.m_Symbol), m_Types.I1());
            m_Fn.Store(m_Fn.Cast(CastOp::Trunc, m_Fn.Argument("%arg" + std::to_string(i)), m_Types.I1()), local.m_Slot);
        }
        else
        {
            local.m_Slot = m_Fn.StackSlot(SlotName(p.m_Symbol), Ir(p.m_Type));
            m_Fn.FrameStore(m_Fn.Argument("%arg" + std::to_string(i)), local.m_Slot);
        }
        if (Debug())
        {
            DebugVariable(p.m_Name, p.m_Span.m_Start, p.m_Type, local.m_Slot.m_Ptr, static_cast<unsigned>(i + 1));
        }
        if (p.m_Type.NeedsCleanup())
        {
            local.m_Live = m_Fn.StackSlot(Live(p.m_Symbol), m_Types.I1());
            m_Fn.FrameStore(m_Fn.Boolean(true), local.m_Live);
            MovedSlots(p.m_Symbol);
            m_Scopes.back().emplace_back(LocalResource(p.m_Symbol, p.m_Type));
        }
    }
}
auto Backend::Operands(const Expr& call) -> std::vector<Arg>
{
    std::vector<Arg> out;
    out.reserve(call.m_Args.size());
    const auto* c = CCallee(call);
    const Function* indirectCallee = nullptr;
    if (m_SafeOpt.m_Aggregate && m_CurrentFunction != nullptr && call.m_Kind == Expr::Kind::Call &&
        call.m_DynSlot == -1 && !call.m_LinkName.Empty())
    {
        if (const auto k_Found = m_Partition.m_Functions.find(call.m_LinkName.Str());
            k_Found != m_Partition.m_Functions.end() && k_Found->second != nullptr &&
            k_Found->second->m_CAbi == Function::CAbi::None)
        {
            indirectCallee = k_Found->second;
        }
    }
    const auto k_CanZeroCopyIndirect = [&](size_t i, const Expr& arg) -> bool
    {
        if (indirectCallee == nullptr || call.m_Args.size() != indirectCallee->m_Parameters.size() ||
            i >= indirectCallee->m_Parameters.size())
        {
            return false;
        }
        const auto& param = indirectCallee->m_Parameters[i];
        if (param.m_MutableBinding || param.m_RawAddress || param.m_Type.NeedsCleanup() ||
            param.m_Type.ContainsInteriorMut())
        {
            return false;
        }
        if (arg.m_Kind != Expr::Kind::Name || !arg.m_LinkName.Empty() || arg.m_Symbol < 0 ||
            !m_Locals.contains(arg.m_Symbol))
        {
            return false;
        }
        const auto& type = arg.m_Type;
        if (type.NeedsCleanup() || type.ContainsInteriorMut())
        {
            return false;
        }
        if (!IsImmutableLocalInFunction(*m_CurrentFunction, arg.m_Symbol))
        {
            return false;
        }
        for (size_t j = 0; j < call.m_Args.size(); ++j)
        {
            if (j == i)
            {
                continue;
            }
            const auto& other = *call.m_Args[j];
            if (ClassifyPassing(other.m_Type) == Passing::Indirect && other.m_Kind == Expr::Kind::Name &&
                other.m_LinkName.Empty() && other.m_Symbol == arg.m_Symbol)
            {
                return false;
            }
        }
        return true;
    };
    const auto k_Append = [&](size_t i, std::vector<Arg>& intoOut)
    {
        const auto& arg = *call.m_Args[i];
        const auto& type = arg.m_Type;
        if (c && c->m_CParams[i].m_Kind != CPass::Kind::Scalar)
        {
            // R6a.6: a C record (or Win64 i128) goes through a fresh caller copy.
            const auto k_Copy = Scratch(type);
            if (Memory(type))
            {
                Into(arg, k_Copy);
            }
            else
            {
                m_Fn.Store(Expression(arg), k_Copy);
            }
            CArguments(c->m_CParams[i], k_Copy, intoOut);
            return;
        }
        switch (ClassifyPassing(type))
        {
        case Passing::Scalar:
        {
            auto value = Expression(arg);
            if (!c && type.Slice())
            {
                intoOut.emplace_back(m_Fn.Extract(value, 0));
                intoOut.emplace_back(m_Fn.Extract(value, 1));
                break;
            }
            if (value.m_Type == m_Types.I1())
            {
                value = WidenBool(value);
            }
            intoOut.emplace_back(value);
            break;
        }
        case Passing::Direct:
        {
            // Read at the argument's position: later arguments may mutate the place.
            const auto k_Place = View(arg);
            for (const auto& leaf : m_Fn.LoadLeaves(k_Place))
            {
                intoOut.emplace_back(leaf.m_Type == m_Types.I1() ? WidenBool(leaf) : leaf);
            }
            break;
        }
        case Passing::Indirect:
        {
            if (k_CanZeroCopyIndirect(i, arg))
            {
                Arg zeroCopy(Address(arg), m_Types);
                zeroCopy.m_Slot = {};
                intoOut.push_back(zeroCopy);
                break;
            }
            const auto k_Copy = Scratch(type);
            Into(arg, k_Copy);
            intoOut.emplace_back(k_Copy, m_Types);
            break;
        }
        }
    };
    if (call.m_OperandsFirst && call.m_Args.size() > 1)
    {
        // c7 slice 4: the arguments after the first run first (the borrow engine's order); the
        // IR operands stay in parameter order.
        std::vector<std::vector<Arg>> parts(call.m_Args.size());
        for (size_t step = 1; step <= call.m_Args.size(); ++step)
        {
            const size_t k_I = step % call.m_Args.size();
            k_Append(k_I, parts[k_I]);
        }
        for (auto& part : parts)
        {
            out.insert(out.end(), part.begin(), part.end());
        }
    }
    else
    {
        for (size_t i = 0; i < call.m_Args.size(); ++i)
        {
            k_Append(i, out);
        }
    }
    for (const auto& arg : call.m_Args)
    {
        Consume(*arg);
    }
    return out;
}
auto Backend::ProjectionCallee(const std::string& linkName) -> const Function*
{
    if (m_CurrentUnit >= m_Program.m_Units.size())
    {
        return nullptr;
    }
    if (const auto k_Known = m_Projections.find(linkName); k_Known != m_Projections.end())
    {
        return k_Known->second;
    }
    const Function* found = nullptr;
    if (const auto k_Callee = m_Partition.m_Functions.find(linkName);
        k_Callee != m_Partition.m_Functions.end() && InlineProjection(*k_Callee->second))
    {
        // The callee's unit by address: the caller's own (its source is in the CGU key, as a
        // provider's is for an instance) or a direct import whose interface_text printed the
        // body: only a public_symbol gets an `inline` line, so a private callee reached through
        // an import (a generic instance's helper) stays a call rather than risk a stale key.
        const auto* target = k_Callee->second;
        const auto k_Within = [&](size_t unit)
        {
            const auto& fns = m_Program.m_Units[unit]->m_Module.m_Functions;
            return !fns.empty() && target >= fns.data() && target < fns.data() + fns.size();
        };
        const auto k_ImportOrder = DeepImportOrder(m_Program, m_CurrentUnit);
        if (!k_ImportOrder)
        {
            std::fputs("internal error: invalid import graph in ABI lookup\n", stderr);
            std::fflush(stderr);
            std::abort();
        }
        if (k_Within(m_CurrentUnit) || (target->m_PublicSymbol && std::ranges::any_of(*k_ImportOrder, k_Within)))
        {
            found = target;
        }
    }
    m_Projections.emplace(linkName, found);
    return found;
}
auto Backend::InlineCall(const Expr& call) -> std::optional<Value>
{
    if (call.m_DynSlot != -1 || call.m_LinkName.Empty() || call.m_OperandsFirst || Memory(call.m_Type) ||
        Returning(call.m_Type) == Passing::Indirect)
    {
        return std::nullopt;
    }
    const auto* f = ProjectionCallee(call.m_LinkName);
    if (!f || f->m_Parameters.size() != call.m_Args.size())
    {
        return std::nullopt;
    }
    // Each argument once, in order, into a slot the body's parameter names read: a lone memory
    // argument in place (the body only reads), else a copy taken at the argument's position
    // (a later argument may write the place). A body name may share a symbol number with a
    // caller local: the caller's entry is restored after.
    std::vector<std::pair<int, std::optional<Local>>> saved;
    saved.reserve(call.m_Args.size());
    std::vector<Addr> slots;
    slots.reserve(call.m_Args.size());
    // The argument copies are dead once the scalar body value is computed (a projection never
    // yields an address into them): hand them back here, like call_value's Indirect copies,
    // so a statement of many inlined calls reuses one slot per type.
    const auto k_Mark = m_TakenScratch.size();
    for (const auto& arg : call.m_Args)
    {
        if (Memory(arg->m_Type) && call.m_Args.size() == 1)
        {
            slots.push_back(View(*arg));
        }
        else if (Memory(arg->m_Type))
        {
            const auto k_Slot = Scratch(arg->m_Type);
            Into(*arg, k_Slot);
            slots.push_back(k_Slot);
        }
        else
        {
            const auto k_Slot = Scratch(arg->m_Type);
            m_Fn.Store(Expression(*arg), k_Slot);
            slots.push_back(k_Slot);
        }
    }
    for (const auto& arg : call.m_Args)
    {
        Consume(*arg);
    }
    for (size_t i = 0; i < slots.size(); ++i)
    {
        const int k_Symbol = f->m_Parameters[i].m_Symbol;
        const auto k_Old = m_Locals.find(k_Symbol);
        saved.emplace_back(k_Symbol, k_Old == m_Locals.end() ? std::nullopt : std::optional<Local>(k_Old->second));
        m_Locals[k_Symbol] = Local{slots[i], {}};
    }
    ++m_Inlining;
    auto value = Expression(*InlineProjection(*f));
    --m_Inlining;
    for (auto& [symbol, old] : saved)
    {
        if (old)
        {
            m_Locals[symbol] = *old;
        }
        else
        {
            m_Locals.erase(symbol);
        }
    }
    ReleaseScratch(k_Mark);
    return value;
}
auto Backend::CallValue(const Expr& call, const Addr& dest) -> Value
{
    if (auto inlined = InlineCall(call))
    {
        return *inlined;
    }
    auto args = Operands(call);
    if (HasFailure())
    {
        return {};
    }
    const auto* c = CCallee(call);
    Addr retSlot;
    const bool k_LoadIndirect = !c && !dest && Returning(call.m_Type) == Passing::Indirect;
    if (k_LoadIndirect)
    {
        retSlot = Scratch(call.m_Type);
    }
    auto value = Invoke(call, args, k_LoadIndirect ? retSlot : dest);
    if (HasFailure())
    {
        return {};
    }
    if (c)
    {
        // R6a.6: C argument copies are freed with the statement's scratch. A Coerce scalar
        // result (Win64 `i128` as `<2 x i64>`) is reread through a scratch slot.
        if (c->m_CResult.m_Kind == CPass::Kind::Coerce && !Memory(call.m_Type))
        {
            const auto k_Spill = Scratch(call.m_Type);
            CStoreResult(c->m_CResult, value, k_Spill);
            return m_Fn.Load(k_Spill);
        }
        return value;
    }
    // args holds one entry per IR parameter: a Direct argument spans its leaves.
    size_t index = 0;
    for (size_t i = 0; i < call.m_Args.size(); ++i)
    {
        const auto k_How = ClassifyPassing(call.m_Args[i]->m_Type);
        if (k_How == Passing::Direct)
        {
            index += m_Types.Leaves(Ir(call.m_Args[i]->m_Type)).size();
            continue;
        }
        if (call.m_Args[i]->m_Type.Slice())
        {
            index += 2;
            continue;
        }
        const auto k_At = index++;
        if (k_How == Passing::Indirect)
        {
            const auto k_Slot = args[k_At].m_Slot;
            if (!k_Slot)
            {
                continue;
            }
            const auto k_Taken = std::find_if(m_TakenScratch.rbegin(), m_TakenScratch.rend(),
                                              [&](const Addr& entry)
                                              {
                                                  return entry.m_Ptr == k_Slot;
                                              });
            if (k_Taken == m_TakenScratch.rend())
            {
                FailInternal("internal error: argument copy released twice");
                return {};
            }
            const auto k_Freed = *k_Taken;
            m_TakenScratch.erase(std::next(k_Taken).base());
            m_SpareScratch[Ir(call.m_Args[i]->m_Type)].push_back(k_Freed);
        }
    }
    if (k_LoadIndirect)
    {
        value = m_Fn.Load(retSlot);
        const auto k_Taken = std::find_if(m_TakenScratch.rbegin(), m_TakenScratch.rend(),
                                          [&](const Addr& entry)
                                          {
                                              return entry.m_Ptr == retSlot.m_Ptr;
                                          });
        if (k_Taken == m_TakenScratch.rend())
        {
            FailInternal("internal error: return scratch released twice");
            return {};
        }
        const auto k_Freed = *k_Taken;
        m_TakenScratch.erase(std::next(k_Taken).base());
        m_SpareScratch[Ir(call.m_Type)].push_back(k_Freed);
    }
    return value;
}
auto Backend::VtableSlot(const Value& table, std::size_t count, std::size_t index) -> Value
{
    const auto k_Slots = Addr::Assume(m_Types, table, m_Types.Array(count, m_Types.Ptr()));
    return m_Fn.Load(m_Fn.Element(k_Slots, m_Fn.Integer(m_Types.I64(), std::to_string(index)), true));
}
auto Backend::DynamicCall(const Expr& call, const std::vector<Arg>& operands, const Addr& dest) -> Value
{
    // The signature from the call's own argument and result types; the `&I` receiver (Scalar
    // {ptr, ptr}) becomes the thin data pointer the implementing method takes.
    Function shape;
    shape.m_Result = call.m_Type;
    for (const auto& arg : call.m_Args)
    {
        Agni::Parameter p{};
        p.m_Type = arg->m_Type;
        p.m_MutableBinding = true;
        p.m_RawAddress = true;
        shape.m_Parameters.push_back(std::move(p));
    }
    shape.m_LinkName = "dyn";
    auto signature = this->Signature(shape);
    signature.m_Params[0] = m_Types.Ptr();
    const auto k_Fat = operands[0].m_Value;
    const auto k_Data = m_Fn.Extract(k_Fat, 0);
    const auto k_Table = m_Fn.Extract(k_Fat, 1);
    // d3 slice 3: a `&Fn(..)` call (no Interface) uses slot 0 of a one-call-slot vtable.
    const auto k_Count = call.m_DynInterface ? call.m_DynInterface->m_Requirements.size() : 1;
    const auto k_Target = VtableSlot(k_Table, k_Count, static_cast<std::size_t>(call.m_DynSlot));
    std::vector<Arg> arguments = operands;
    arguments[0] = Arg(k_Data);
    auto result = m_Fn.CallIndirect(signature, k_Target, arguments, signature.m_Sret ? &dest : nullptr);
    if (call.m_Args[0]->m_Type.OwnedClosure())
    {
        // d4 slice 3 (D753): an `own FnOnce(..)` call consumed `f`: free its box now. d4
        // slice 4 (D756): slot 0 (once_thunk) consumed the env itself, so no drop here.
        ReleaseOwnedClosure(k_Fat, false);
    }
    return result ? *result : Value{};
}
// R4d d2: a call through a `fn(..)` pointer (args[0], one Scalar `ptr` operand). The signature
// comes from the call's own argument and result types, which equal the pointer type's
// (coerced by the checker), so it is the ABI of the named function it points at.
auto Backend::PointerCall(const Expr& call, const std::vector<Arg>& operands, const Addr& dest) -> Value
{
    if (const auto* c = CCallee(call))
    {
        // R6a.7: `extern C fn(..)`: the C convention of the pointer's type (operands were
        // built by the C rows of c_callee, args[0] included).
        const std::vector<Arg> k_Arguments(operands.begin() + 1, operands.end());
        auto result = m_Fn.CallIndirect(*c, operands[0].m_Value, k_Arguments, c->m_Sret ? &dest : nullptr);
        return result ? *result : Value{};
    }
    Function shape;
    shape.m_Result = call.m_Type;
    for (size_t i = 1; i < call.m_Args.size(); ++i)
    {
        Agni::Parameter p{};
        p.m_Type = call.m_Args[i]->m_Type;
        p.m_MutableBinding = true;
        p.m_RawAddress = true;
        shape.m_Parameters.push_back(std::move(p));
    }
    shape.m_LinkName = "fnptr";
    const auto k_Signature = this->Signature(shape);
    const auto k_Target = operands[0].m_Value;
    const std::vector<Arg> k_Arguments(operands.begin() + 1, operands.end());
    auto result = m_Fn.CallIndirect(k_Signature, k_Target, k_Arguments, k_Signature.m_Sret ? &dest : nullptr);
    return result ? *result : Value{};
}
auto Backend::Invoke(const Expr& f, const std::vector<Arg>& operands, const Addr& dest) -> Value
{
    if (f.m_DynSlot >= 0)
    {
        return DynamicCall(f, operands, dest);
    }
    if (f.m_DynSlot == Expr::k_FnPointerSlot)
    {
        return PointerCall(f, operands, dest);
    }
    const auto* variadic = m_Module.LookupCallee(f.m_LinkName).m_Variadic ? CCallee(f) : nullptr;
    const auto& callee = variadic ? *variadic : m_Module.LookupCallee(f.m_LinkName);
    auto result = m_Fn.Call(callee, operands, callee.m_Sret ? &dest : nullptr);
    return result ? *result : Value{};
}
// The Direct result as the IR return type (IrTypes::flat). A nested result is copied leaf by
// leaf into `%retflat` and loaded whole: never a load of the nested `%retslot` as the flat type
// (padding and layout differ), never an insertvalue chain (fast-builds-p1b-plan D26).
auto Backend::DirectResult() -> Value
{
    const auto k_Flat = m_Types.Flat(m_ResultSlot.m_Pointee);
    if (k_Flat == m_ResultSlot.m_Pointee)
    {
        return m_Fn.Load(m_ResultSlot);
    }
    const auto k_Packed = m_Fn.StackSlot("%retflat", k_Flat);
    const auto& leaves = m_Types.Leaves(m_ResultSlot.m_Pointee);
    for (size_t i = 0; i < leaves.size(); ++i)
    {
        const auto k_Leaf = m_Fn.Load(m_Fn.At(m_ResultSlot, leaves[i].m_Path));
        m_Fn.Store(k_Leaf, m_Fn.At(k_Packed, {i}));
    }
    return m_Fn.Load(k_Packed);
}
void Backend::FinishReturn()
{
    if (m_AsyncFrame)
    {
        AsyncComplete(); // R9 step 4: `try` / fallthrough inside a poll body
        return;
    }
    FlushTemporaries();
    CleanupFrom(0);
    if (m_ResultIndirect)
    {
        m_Fn.Ret();
    }
    else if (m_CResult.m_Kind == CPass::Kind::Coerce)
    {
        m_Fn.Ret(CLoadResult(m_CResult, m_ResultSlot));
    }
    else
    {
        m_Fn.Ret(DirectResult());
    }
}
void Backend::EmitEntryPoint()
{
    if (!m_Options.m_FuzzTarget.empty())
    {
        // H1.5 slice 5d (D83): libFuzzer brings `main`; the entry CGU defines its callback.
        m_Module.FuzzEntryPoint(m_Module.LookupCallee(m_Options.m_FuzzTarget));
        return;
    }
    if (m_Options.m_Test || m_Options.m_Bench)
    {
        // L3 (D639): every test (and bench smoke under --test, D-GX.2) or bench (under --bench)
        // of the root package's modules, in unit then declaration order.
        std::vector<Callee> entries;
        std::string list;
        size_t smokeIndex = 0;
        size_t filteredOut = 0;
        const auto& root = *m_Program.m_Units[0];
        for (const auto& unit : m_Program.m_Units)
        {
            if (unit->m_ShippedStd || unit->m_PackageId != root.m_PackageId)
            {
                continue;
            }
            const std::string k_Spelled = SpelledUnitModuleName(*unit);
            for (const auto& f : unit->m_Module.m_Functions)
            {
                if (m_Options.m_Test && f.m_Test)
                {
                    if (!UnitTestMatchesFilter(*unit, f, m_Options.m_TestFilter))
                    {
                        ++filteredOut;
                        continue;
                    }
                    entries.push_back(m_Module.LookupCallee(f.m_LinkName));
                    list += k_Spelled + '\t' + (f.m_TestPanics.empty() ? "-" : f.m_TestPanics) + '\t' + f.m_TestName;
                    if (f.m_TestSerial || !f.m_TestTags.empty())
                    {
                        list += '\t';
                        bool firstMeta = true;
                        if (f.m_TestSerial)
                        {
                            list += "@serial";
                            firstMeta = false;
                        }
                        for (const auto& tag : f.m_TestTags)
                        {
                            if (!firstMeta)
                            {
                                list += ',';
                            }
                            firstMeta = false;
                            list += tag;
                        }
                    }
                    list += '\n';
                }
                else if (m_Options.m_Test && f.m_Bench)
                {
                    if (!UnitTestMatchesFilter(*unit, f, m_Options.m_TestFilter))
                    {
                        ++filteredOut;
                        continue;
                    }
                    const Callee k_Smoke{
                        "$bench.smoke." + std::to_string(smokeIndex++), m_Types.VoidType(), {}, {}, {}};
                    m_Module.Declare(k_Smoke);
                    m_Fn.Define("internal", k_Smoke, {}, {});
                    if (Debug())
                    {
                        m_Sink.DebugArtificial(k_Smoke.m_Name);
                    }
                    const auto k_BencherIr = m_Types.Array(8, m_Types.I64());
                    const auto k_Slot = m_Fn.StackSlot("%bencher", k_BencherIr);
                    m_Fn.Memset0(k_Slot);
                    const auto k_One = m_Fn.Integer(m_Types.I64(), "1");
                    m_Fn.Store(k_One, m_Fn.Element(k_Slot, m_Fn.Integer(m_Types.I64(), "0"), true));
                    m_Fn.Store(k_One, m_Fn.Element(k_Slot, m_Fn.Integer(m_Types.I64(), "1"), true));
                    m_Fn.Call(m_Module.LookupCallee(f.m_LinkName), {Arg{k_Slot.Value(m_Types)}});
                    m_Fn.Ret();
                    m_Fn.Close();
                    entries.push_back(k_Smoke);
                    list += k_Spelled + "\t-\tbench " + f.m_TestName + '\n';
                }
                else if (m_Options.m_Bench && f.m_Bench)
                {
                    entries.push_back(m_Module.LookupCallee(f.m_LinkName));
                    list += k_Spelled + '\t' + f.m_TestName + '\n';
                }
            }
        }
        if (m_Options.m_Test && filteredOut > 0)
        {
            list += "#filtered\t" + std::to_string(filteredOut) + '\n';
        }
        if (m_Options.m_Bench)
        {
            m_Module.BenchEntryPoint(entries, list);
        }
        else
        {
            m_Module.TestEntryPoint(entries, list);
        }
        return;
    }
    // LC7: runtime startup hooks come strictly from `@runtime::hook(...)` on shipped-std
    // declarations.
    StartupHooks hooks;
    const bool k_Posix = std::string_view{m_Program.m_Target->m_Os} != "windows";
    const Function* asyncMainRunner = nullptr;
    for (const auto& unit : m_Program.m_Units)
    {
        if (!unit->m_ShippedStd)
        {
            continue;
        }
        for (const auto& f : unit->m_Module.m_Functions)
        {
            for (const auto& a : f.m_Annotations)
            {
                if (a.m_Space != "runtime" || a.m_Name != "hook" || !a.m_Text)
                {
                    continue;
                }
                if (*a.m_Text == "args")
                {
                    hooks.m_Args = hooks.m_Args || k_Posix;
                }
                else if (*a.m_Text == "ignore_sigpipe")
                {
                    hooks.m_IgnoreSigpipe = hooks.m_IgnoreSigpipe || k_Posix;
                }
                else if (*a.m_Text == "main_thread")
                {
                    hooks.m_MainThread = true;
                }
                else if (*a.m_Text == "executable")
                {
                    hooks.m_Executable = true;
                }
                else if (*a.m_Text == "async_main" && f.m_Generics.empty() && !f.m_AsyncFunction)
                {
                    asyncMainRunner = &f;
                }
            }
        }
    }
    for (const auto& unit : m_Program.m_Units)
    {
        for (const auto& f : unit->m_Module.m_Functions)
        {
            if (f.m_PanicHook)
            {
                hooks.m_PanicHook = f.m_LinkName;
                hooks.m_PanicHookExternal = std::ranges::none_of(m_Cgu.m_Fns,
                                                                 [&](const auto& entry)
                                                                 {
                                                                     return entry.m_Function == &f;
                                                                 });
                break;
            }
        }
        if (!hooks.m_PanicHook.empty())
        {
            break;
        }
    }
    const Function* asyncMainEntry = nullptr;
    for (const auto& f : m_Program.m_Units[0]->m_Module.m_Functions)
    {
        if (f.m_Name == "$async_main" && f.m_Parameters.empty() && !f.m_AsyncFunction)
        {
            asyncMainEntry = &f;
            break;
        }
    }
    for (const auto& f : m_Program.m_Units[0]->m_Module.m_Functions)
    {
        if (f.m_Name == "main")
        {
            hooks.m_SignedStatus = !f.m_Result.Integer() || f.m_Result.SignedInt();
            if (f.m_AsyncFunction)
            {
                if (asyncMainEntry)
                {
                    m_Module.EntryPoint(m_Module.LookupCallee(asyncMainEntry->m_LinkName), hooks);
                    continue;
                }
                if (f.m_AsyncOp && f.m_AsyncPoll && asyncMainRunner)
                {
                    const auto k_Ctor = m_Module.LookupCallee(f.m_LinkName);
                    const auto k_Runner = m_Module.LookupCallee(asyncMainRunner->m_LinkName);
                    const auto k_StatusTy = (f.m_Result.m_Form == Type::Form::Named && f.m_Result.Integer())
                                                ? Ir(f.m_Result)
                                                : m_Types.VoidType();
                    const Callee k_Wrapper{"$async.main", k_StatusTy, {}, {}, {}};
                    m_Module.Declare(k_Wrapper);
                    m_Fn.Define("internal", k_Wrapper, {}, {});
                    if (Debug())
                    {
                        m_Sink.DebugArtificial(k_Wrapper.m_Name);
                    }
                    auto opSlot = m_Fn.StackSlot("%main.op", Ir(f.m_AsyncOp->m_Type));
                    auto ctorVal = m_Fn.Call(k_Ctor, {}, k_Ctor.m_Sret ? &opSlot : nullptr);
                    if (!k_Ctor.m_Sret && ctorVal)
                    {
                        if (Returning(f.m_AsyncOp->m_Type) == Passing::Direct)
                        {
                            m_Fn.StoreLeaves(*ctorVal, opSlot);
                        }
                        else
                        {
                            m_Fn.Store(*ctorVal, opSlot);
                        }
                    }
                    std::vector<Arg> runArgs;
                    runArgs.emplace_back(opSlot.Value(m_Types));
                    if (k_Runner.m_Params.size() >= 2)
                    {
                        runArgs.emplace_back(
                            m_Module.FunctionAddress(m_Module.LookupCallee(f.m_AsyncPoll->m_LinkName)));
                    }
                    auto exitVal = m_Fn.Call(k_Runner, runArgs);
                    if (k_StatusTy == m_Types.VoidType())
                    {
                        m_Fn.Ret();
                    }
                    else if (exitVal && k_Runner.m_Result == k_StatusTy)
                    {
                        m_Fn.Ret(*exitVal);
                    }
                    else
                    {
                        m_Fn.Ret(m_Fn.Integer(k_StatusTy, "0"));
                    }
                    m_Fn.Close();
                    m_Module.EntryPoint(k_Wrapper, hooks);
                    continue;
                }
            }
            m_Module.EntryPoint(m_Module.LookupCallee(f.m_LinkName), hooks);
        }
    }
}
} // namespace Agni::Lowering
