#include "cache/snapshot/SyntaxWriterInternal.hpp"

#include <cstddef>
#include <cstdint>

#include "model/Function.hpp"

namespace Agni::SyntaxCodecInternal
{

void AstEncoder::WriteReceiverView(const ReceiverView& rv)
{
    m_W.WriteBool(rv.m_Active);
    m_W.VecSize(rv.m_Entries.size());
    for (const auto& e : rv.m_Entries)
    {
        m_W.VecSize(e.m_FieldNames.size());
        for (const auto& fn : e.m_FieldNames)
        {
            m_W.WriteString(fn);
        }
        m_W.VecSize(e.m_FieldIndices.size());
        for (const size_t k_Fi : e.m_FieldIndices)
        {
            m_W.WriteVarUint(k_Fi);
        }
        m_W.WriteBool(e.m_Exclusive);
        m_W.WriteSpan(e.m_Span);
    }
}

void AstEncoder::WriteFunction(const Function& f)
{
    m_W.WriteString(f.m_Name);
    m_W.WriteString(f.m_LinkName);
    WriteBuiltinAnns(f.m_Annotations);
    WriteUserAnns(f.m_UserAnnotations);
    m_W.WriteString(f.m_InlineHint);
    m_W.WriteString(f.m_DestructorTarget);
    m_W.WriteString(f.m_BorrowFrom);
    m_W.VecSize(f.m_BorrowFromFields.size());
    for (const auto& s : f.m_BorrowFromFields)
    {
        m_W.WriteString(s);
    }
    m_W.VecSize(f.m_BorrowField.size());
    for (const size_t k_X : f.m_BorrowField)
    {
        m_W.WriteVarUint(k_X);
    }
    m_W.WriteU8(static_cast<uint8_t>(f.m_Abi));
    m_W.WriteVarInt(f.m_DynSlot);
    m_W.WriteBool(f.m_BorrowSource.has_value());
    if (f.m_BorrowSource)
    {
        m_W.WriteVarUint(*f.m_BorrowSource);
    }
    m_W.VecSize(f.m_BorrowFromMore.size());
    for (const auto& s : f.m_BorrowFromMore)
    {
        m_W.WriteString(s);
    }
    m_W.WriteBool(f.m_BorrowSourcesMore != nullptr);
    if (f.m_BorrowSourcesMore)
    {
        m_W.VecSize(f.m_BorrowSourcesMore->size());
        for (const size_t k_X : *f.m_BorrowSourcesMore)
        {
            m_W.WriteVarUint(k_X);
        }
    }
    m_W.WriteSpan(f.m_ReceiverViewSpan);
    m_W.VecSize(f.m_ReceiverViewEntries.size());
    for (const auto& s : f.m_ReceiverViewEntries)
    {
        m_W.WriteString(s);
    }
    WriteReceiverView(f.m_ExportedReceiverView);
    WriteReceiverView(f.m_InferredReceiverView);
    m_W.WriteSpan(f.m_Span);

    uint64_t flags = 0;
    const auto k_SetBit = [&](unsigned bit, bool v)
    {
        if (v)
        {
            flags |= (uint64_t{1} << bit);
        }
    };
    k_SetBit(0, f.m_BorrowCarried);
    k_SetBit(1, f.m_CVariadic);
    k_SetBit(2, f.m_PublicSymbol);
    k_SetBit(3, f.m_Receiver);
    k_SetBit(4, f.m_LinearConsumer);
    k_SetBit(5, f.m_FreshLoan);
    k_SetBit(6, f.m_CarriedView);
    k_SetBit(7, f.m_ForeignSymbol);
    k_SetBit(8, f.m_ForeignTable);
    k_SetBit(10, f.m_StoreResult);
    k_SetBit(11, f.m_ScopedSpawn);
    k_SetBit(12, f.m_ScopeEntry);
    k_SetBit(13, f.m_ScopeBody);
    k_SetBit(14, f.m_UnsafeFunction);
    k_SetBit(15, f.m_ConstFn);
    k_SetBit(16, f.m_ConstReady);
    k_SetBit(17, f.m_PackageOnly);
    k_SetBit(18, f.m_NeverResult);
    k_SetBit(19, f.m_Instance);
    k_SetBit(20, f.m_BodyPortable);
    k_SetBit(21, f.m_SummarySkipped);
    k_SetBit(22, f.m_Poisoned);
    k_SetBit(23, f.m_SealedBuiltin);
    k_SetBit(24, f.m_Builtin);
    k_SetBit(25, f.m_DefaultBodyTemplate);
    k_SetBit(26, f.m_DefaultNeedsRecord);
    k_SetBit(27, f.m_DefaultNeedsEnum);
    k_SetBit(28, f.m_HasDefaultBody);
    k_SetBit(29, f.m_Placeholder);
    k_SetBit(30, f.m_PartialBody);
    k_SetBit(31, f.m_ExpressionBody);
    k_SetBit(32, f.m_Closure);
    k_SetBit(33, f.m_ClosureScanned);
    k_SetBit(34, f.m_ClosureRewritten);
    k_SetBit(35, f.m_ReceiverViewWritten);
    k_SetBit(36, f.m_Test);
    k_SetBit(37, f.m_TestSerial);
    k_SetBit(38, f.m_Bench);
    k_SetBit(39, f.m_PanicHook);
    k_SetBit(40, f.m_AsyncFunction);
    k_SetBit(42, f.m_InferClosureResult);
    k_SetBit(43, f.m_AssociatedSyntax);
    flags |= (static_cast<uint64_t>(f.m_WrittenReceiverMode) & 0x7u) << 44u;
    k_SetBit(47, f.m_AmbiguousColonQualifier);
    m_W.WriteVarUint(flags);
    m_W.WriteU8(static_cast<uint8_t>(f.m_CAbi));
    m_W.WriteU8(f.m_ReflectSlot);
    m_W.WriteU8(f.m_BuiltinSlot);

    m_W.VecSize(f.m_TargetFeatures.size());
    for (const auto& s : f.m_TargetFeatures)
    {
        m_W.WriteString(s);
    }
    m_W.VecSize(f.m_InheritedTargetFeatures.size());
    for (const auto& s : f.m_InheritedTargetFeatures)
    {
        m_W.WriteString(s);
    }
    WriteGenericParams(f.m_Generics);
    WriteGenericParams(f.m_OwnerBounds);
    m_W.WriteSpan(f.m_OwnerBoundsSpan);
    m_W.WriteVarUint(f.m_OwnerGenerics);
    WriteOptType(f.m_MethodType);
    m_W.WriteBool(f.m_ConformanceStatement.has_value());
    if (f.m_ConformanceStatement)
    {
        m_W.WriteVarUint(*f.m_ConformanceStatement);
    }
    m_W.VecSize(f.m_AlsoImplements.size());
    for (const size_t k_X : f.m_AlsoImplements)
    {
        m_W.WriteVarUint(k_X);
    }
    WriteOptType(f.m_ReceiverPath);
    WriteOptType(f.m_ConformanceQualifier);
    m_W.WriteBool(f.m_BoundArguments != nullptr);
    if (f.m_BoundArguments)
    {
        m_W.VecSize(f.m_BoundArguments->size());
        for (const auto& t : *f.m_BoundArguments)
        {
            WriteType(t);
        }
    }
    WriteType(f.m_Result);
    m_W.VecSize(f.m_Parameters.size());
    for (const auto& p : f.m_Parameters)
    {
        m_W.WriteString(p.m_Name);
        WriteType(p.m_Type);
        m_W.WriteSpan(p.m_Span);
        m_W.WriteBool(p.m_MutableBinding);
        m_W.WriteVarInt(p.m_Symbol);
        m_W.WriteBool(p.m_RawAddress);
        m_W.WriteBool(p.m_Params);
        uint8_t pflags = 0;
        if (p.m_Pinning)
        {
            pflags |= 1u;
        }
        if (p.m_HasDefault)
        {
            pflags |= 2u;
        }
        m_W.WriteU8(pflags);
        if (p.m_HasDefault)
        {
            m_W.WriteSpan(p.m_DefaultSpan);
            WriteOptExpr(p.m_DefaultExpr.get());
        }
    }
    m_W.VecSize(f.m_ReplacesParameters.size());
    for (const bool k_Rv : f.m_ReplacesParameters)
    {
        m_W.WriteBool(k_Rv);
    }
    m_W.VecSize(f.m_ReplacementSpans.size());
    for (const auto& sp : f.m_ReplacementSpans)
    {
        m_W.WriteSpan(sp);
    }
    m_W.VecSize(f.m_ReplacementCalls.size());
    for (const auto& rc : f.m_ReplacementCalls)
    {
        m_W.WriteString(rc.m_Callee);
        m_W.WriteVarUint(rc.m_CalleeParameter);
        m_W.WriteVarUint(rc.m_Parameter);
        m_W.WriteSpan(rc.m_Span);
    }
    WriteOptStmt(f.m_Body.Get());
    m_W.WriteSpan(f.m_LazyBody);
    WriteTargetPreds(f.m_TargetConditions);
    m_W.VecSize(f.m_ClosureOuter.size());
    for (const auto& s : f.m_ClosureOuter)
    {
        m_W.WriteString(s);
    }
    m_W.VecSize(f.m_ClosureMoves.size());
    for (const auto& s : f.m_ClosureMoves)
    {
        m_W.WriteString(s);
    }
    m_W.VecSize(f.m_ClosureCaptures.size());
    for (const auto& c : f.m_ClosureCaptures)
    {
        m_W.WriteString(c.m_Name);
        uint8_t cbits = 0;
        if (c.m_Assigned)
        {
            cbits |= (1u << 0u);
        }
        if (c.m_Receiver)
        {
            cbits |= (1u << 1u);
        }
        if (c.m_Called)
        {
            cbits |= (1u << 2u);
        }
        if (c.m_ByCopy)
        {
            cbits |= (1u << 3u);
        }
        if (c.m_WrittenThrough)
        {
            cbits |= (1u << 4u);
        }
        if (c.m_Moved)
        {
            cbits |= (1u << 5u);
        }
        if (c.m_Consumed)
        {
            cbits |= (1u << 6u);
        }
        const bool k_HasPath = !c.m_Path.empty();
        if (k_HasPath)
        {
            cbits |= (1u << 7u);
        }
        m_W.WriteU8(cbits);
        if (k_HasPath)
        {
            m_W.WriteString(c.m_Path);
        }
        m_W.WriteU8(c.m_Reborrow);
        m_W.VecSize(c.m_Methods.size());
        for (const auto& m : c.m_Methods)
        {
            m_W.WriteString(m);
        }
        m_W.VecSize(c.m_Passed.size());
        for (const auto& pr : c.m_Passed)
        {
            m_W.WriteString(pr.first);
            m_W.WriteVarUint(pr.second);
        }
    }
    m_W.VecSize(f.m_PartialMoves.size());
    for (const auto& pm : f.m_PartialMoves)
    {
        m_W.WriteVarInt(pm.first);
        m_W.VecSize(pm.second.size());
        for (const size_t k_X : pm.second)
        {
            m_W.WriteVarUint(k_X);
        }
    }
    m_W.WriteSpan(f.m_Doc);
    m_W.WriteString(f.m_TestName);
    m_W.WriteString(f.m_TestPanics);
    m_W.VecSize(f.m_TestTags.size());
    for (const auto& t : f.m_TestTags)
    {
        m_W.WriteString(t);
    }
}

} // namespace Agni::SyntaxCodecInternal
