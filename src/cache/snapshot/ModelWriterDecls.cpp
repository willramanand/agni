#include "cache/snapshot/ModelWriter.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/PointerLookup.hpp"
#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"

namespace Agni::SnapshotInternal
{

void AstWriter::WriteField(const Field& f)
{
    m_W.WriteString(f.m_Name);
    WriteType(f.m_Type);
    m_W.WriteSpan(f.m_Span);
    m_W.WriteBool(f.m_PublicSymbol);
    m_W.WriteBool(f.m_PackageOnly);
    m_W.WriteSpan(f.m_Doc);
    WriteBuiltinAnns(f.m_Annotations);
    WriteUserAnns(f.m_UserAnnotations);
    m_W.WriteBool(f.m_HasDefault);
}

void AstWriter::WriteStructure(const Structure& s, bool isProgramOwned)
{
    if (!s.m_AsyncFn && (!s.m_AsyncSlots.empty() || s.m_AsyncStates != 0))
    {
        m_Ok = false; // a frame layout without its async fn: not an operation type
        return;
    }
    WriteFnRef(s.m_Destructor);
    // `Structure::interface_methods` is persisted in
    // `ProgramTablesBlob::struct_interface_methods` so cross-module stdlib impls
    // (`std.path` -> `StringView impl PathLike`, etc.) survive subset-filtered
    // union-merges.
    if (s.m_Tuple)
    {
        auto* savedTouched = m_TouchedModules;
        m_TouchedModules = nullptr; // tuple's `generic_unit` is an arbitrary first-creator unit
        if (s.m_GenericUnit && m_Ptrs.m_UnitToMod.contains(s.m_GenericUnit))
        {
            WriteUnitRef(s.m_GenericUnit);
        }
        else
        {
            // Pure-stdlib tuple first created by `units[0]`: serialize empty and let
            // `read_structure` assign `fallback_std_unit`.
            m_W.WriteString("");
        }
        m_TouchedModules = savedTouched;
    }
    else
    {
        WriteUnitRef(s.m_GenericUnit);
    }
    if (isProgramOwned)
    {
        WriteStructRef(s.m_InstanceOf);
    }
    m_W.WriteVarUint(s.m_InstanceDepth);
    WriteFnRef(s.m_Closure);
    // G5.0: an async fn's operation type: its fn and the frame the async
    // transform laid out (slot value / flag = field indices; flag 0 = none, else
    // index + 1).
    WriteFnRef(s.m_AsyncFn);
    m_W.WriteVarUint(s.m_AsyncStates);
    m_W.WriteVarUint(s.m_AsyncSlots.size());
    for (const auto& slot : s.m_AsyncSlots)
    {
        m_W.LocalSym(slot.m_Symbol);
        m_W.WriteVarUint(slot.m_Value);
        m_W.WriteVarUint(slot.m_Flag == SIZE_MAX ? 0 : uint64_t{slot.m_Flag} + 1);
    }
    m_W.WriteSpan(s.m_Span);
    m_W.WriteSpan(s.m_Doc);
    m_W.WriteVarUint(s.m_Fields.size());
    for (const auto& fld : s.m_Fields)
    {
        WriteField(fld);
    }
    WriteGenericParams(s.m_Generics);
    m_W.WriteVarUint(s.m_WrittenFields.size());
    for (const auto& wf : s.m_WrittenFields)
    {
        WriteType(wf);
    }
    m_W.WriteVarUint(s.m_InstanceArgs.size());
    for (const auto& ia : s.m_InstanceArgs)
    {
        WriteType(ia);
    }
    WriteTargetPreds(s.m_TargetConditions);
    WriteBuiltinAnns(s.m_Annotations);
    WriteUserAnns(s.m_UserAnnotations);
    m_W.WriteU8(s.m_MetaAnnotationTargets);
    m_W.WriteVarUint(s.m_CEnumMembers.size());
    for (const auto& m : s.m_CEnumMembers)
    {
        m_W.WriteString(m.m_Name);
        m_W.WriteString(m.m_Value);
        m_W.WriteSpan(m.m_Span);
    }
    m_W.WriteVarUint(s.m_LinearConsumers.size());
    for (const auto& lc : s.m_LinearConsumers)
    {
        m_W.WriteString(lc);
    }
    m_W.WriteString(s.m_Name);
    m_W.WriteString(s.m_ModuleName);
    WriteType(s.m_Type);
    uint32_t flags = 0;
    const auto k_SetBit = [&](unsigned bit, bool v)
    {
        if (v)
        {
            flags |= (uint32_t{1} << bit);
        }
    };
    k_SetBit(0, s.m_PublicSymbol);
    k_SetBit(1, s.m_Poisoned);
    k_SetBit(2, s.m_Placeholder);
    k_SetBit(3, s.m_CLayout);
    k_SetBit(4, s.m_Reflect);
    k_SetBit(5, s.m_CUnion);
    k_SetBit(6, s.m_RefStruct);
    k_SetBit(7, s.m_Tuple);
    k_SetBit(8, s.m_Linear);
    k_SetBit(9, s.m_ClosureMutable);
    k_SetBit(10, s.m_ClosureOnce);
    k_SetBit(11, s.m_Distinct);
    k_SetBit(12, s.m_CEnum);
    k_SetBit(13, s.m_COpaque);
    k_SetBit(14, s.m_UnsafeShare);
    k_SetBit(15, s.m_UnsafeTransfer);
    k_SetBit(16, s.m_UnsafeReloadSafe);
    k_SetBit(17, s.m_NotShare);
    k_SetBit(18, s.m_NotTransfer);
    k_SetBit(19, s.m_NotReloadSafe);
    k_SetBit(20, s.m_NotCopy);
    k_SetBit(21, s.m_PromisedCopy);
    k_SetBit(22, s.m_PromisedPlain);
    m_W.WriteVarUint(flags);
    m_W.WriteVarUint(s.m_ShareNeeds.size());
    for (const uint8_t k_X : s.m_ShareNeeds)
    {
        m_W.WriteU8(k_X);
    }
    m_W.WriteVarUint(s.m_TransferNeeds.size());
    for (const uint8_t k_X : s.m_TransferNeeds)
    {
        m_W.WriteU8(k_X);
    }
    m_W.WriteVarUint(s.m_ReloadSafeNeeds.size());
    for (const uint8_t k_X : s.m_ReloadSafeNeeds)
    {
        m_W.WriteU8(k_X);
    }
    if (s.m_NotShare)
    {
        m_W.WriteSpan(s.m_NotShareSpan);
    }
    if (s.m_NotTransfer)
    {
        m_W.WriteSpan(s.m_NotTransferSpan);
    }
    if (s.m_NotReloadSafe)
    {
        m_W.WriteSpan(s.m_NotReloadSafeSpan);
    }
    if (s.m_NotCopy)
    {
        m_W.WriteSpan(s.m_NotCopySpan);
    }
    if (s.m_PromisedCopy)
    {
        m_W.WriteSpan(s.m_PromisedCopySpan);
        m_W.WriteVarUint(s.m_CopyNeeds.size());
        for (const uint8_t k_X : s.m_CopyNeeds)
        {
            m_W.WriteU8(k_X);
        }
    }
    if (s.m_PromisedPlain)
    {
        m_W.WriteSpan(s.m_PromisedPlainSpan);
        m_W.WriteVarUint(s.m_PlainNeeds.size());
        for (const uint8_t k_X : s.m_PlainNeeds)
        {
            m_W.WriteU8(k_X);
        }
    }
    WriteCapFormulas(s.m_CapFormulas);
}

void AstWriter::WriteCapFormulas(const CapFormulas& f)
{
    const bool k_Valid = f.m_Valid && f.m_Graph != nullptr;
    m_W.WriteBool(k_Valid);
    if (!k_Valid)
    {
        return;
    }
    const auto& src = f.m_Graph->m_Nodes;
    std::unordered_map<uint32_t, uint32_t> remap;
    std::vector<CapFormulaNode> local;
    local.push_back({CapFormulaNode::Op::ConstFalse, 0, 0, 0, 0});
    local.push_back({CapFormulaNode::Op::ConstTrue, 0, 0, 0, 0});
    remap.emplace(CapFormulaGraph::k_False, 0);
    remap.emplace(CapFormulaGraph::k_True, 1);
    struct Frame
    {
        uint32_t m_Id;
        bool m_Post;
    };
    std::vector<Frame> stack;
    for (const uint32_t k_Root : f.m_Props)
    {
        if (k_Root < 2 || k_Root >= src.size() || remap.contains(k_Root))
        {
            continue;
        }
        stack.push_back({k_Root, false});
        while (!stack.empty())
        {
            const auto [k_Id, k_Post] = stack.back();
            stack.pop_back();
            if (k_Id < 2 || k_Id >= src.size() || remap.contains(k_Id))
            {
                continue;
            }
            CapFormulaNode node = src[k_Id];
            if (!k_Post && (node.m_Op == CapFormulaNode::Op::And || node.m_Op == CapFormulaNode::Op::Or))
            {
                stack.push_back({k_Id, true});
                if (node.m_Rhs >= 2 && !remap.contains(node.m_Rhs))
                {
                    stack.push_back({node.m_Rhs, false});
                }
                if (node.m_Lhs >= 2 && !remap.contains(node.m_Lhs))
                {
                    stack.push_back({node.m_Lhs, false});
                }
                continue;
            }
            if (node.m_Op == CapFormulaNode::Op::And || node.m_Op == CapFormulaNode::Op::Or)
            {
                node.m_Lhs = remap[node.m_Lhs];
                node.m_Rhs = remap[node.m_Rhs];
            }
            const uint32_t k_LocalId = static_cast<uint32_t>(local.size());
            remap.emplace(k_Id, k_LocalId);
            local.push_back(node);
        }
    }
    m_W.WriteVarUint(local.size());
    for (size_t i = 2; i < local.size(); ++i)
    {
        const auto& n = local[i];
        m_W.WriteU8(static_cast<uint8_t>(n.m_Op));
        m_W.WriteU8(n.m_Prop);
        m_W.WriteVarUint(n.m_ParamIndex);
        m_W.WriteVarUint(n.m_Lhs);
        m_W.WriteVarUint(n.m_Rhs);
    }
    for (const uint32_t k_Root : f.m_Props)
    {
        const auto k_It = remap.find(k_Root);
        m_W.WriteVarUint(k_It != remap.end() ? k_It->second : 0);
    }
}

void AstWriter::WriteEnumeration(const Enumeration& e, bool isProgramOwned, const std::string* overrideModuleName)
{
    m_W.WriteString(e.m_Name);
    m_W.WriteString(overrideModuleName ? *overrideModuleName : e.m_ModuleName);
    WriteType(e.m_Type);
    m_W.WriteSpan(e.m_Span);
    m_W.WriteBool(e.m_PublicSymbol);
    WriteOptType(e.m_ReprType);
    m_W.WriteSpan(e.m_ReprSpan);
    m_W.WriteVarUint(e.m_Variants.size());
    for (const auto& v : e.m_Variants)
    {
        m_W.WriteString(v.m_Name);
        m_W.WriteSpan(v.m_Span);
        m_W.WriteVarUint(v.m_Fields.size());
        for (const auto& f : v.m_Fields)
        {
            WriteField(f);
        }
        m_W.WriteSpan(v.m_Doc);
        m_W.WriteBool(v.m_Wraps);
        WriteTargetPreds(v.m_TargetConditions);
        m_W.WriteBool(v.m_Inactive);
        WriteUserAnns(v.m_UserAnnotations);
        WriteOptExpr(v.m_Discriminant.get());
        m_W.WriteBool(v.m_HasDiscriminant);
        m_W.WriteWide(v.m_DiscriminantValue);
    }
    WriteBuiltinAnns(e.m_Annotations);
    WriteUserAnns(e.m_UserAnnotations);
    WriteGenericParams(e.m_Generics);
    WriteUnitRef(e.m_GenericUnit);
    m_W.WriteVarUint(e.m_WrittenFields.size());
    for (const auto& wf : e.m_WrittenFields)
    {
        m_W.WriteVarUint(wf.size());
        for (const auto& t : wf)
        {
            WriteType(t);
        }
    }
    if (isProgramOwned)
    {
        WriteEnumRef(e.m_InstanceOf);
    }
    m_W.WriteVarUint(e.m_InstanceArgs.size());
    for (const auto& ia : e.m_InstanceArgs)
    {
        WriteType(ia);
    }
    m_W.WriteVarUint(e.m_InstanceDepth);
    WriteFnRef(e.m_Destructor);
    WriteTargetPreds(e.m_TargetConditions);
    uint16_t flags = 0;
    if (e.m_RefEnum)
    {
        flags |= (1u << 0u);
    }
    if (e.m_Linear)
    {
        flags |= (1u << 1u);
    }
    if (e.m_Poisoned)
    {
        flags |= (1u << 2u);
    }
    if (e.m_Placeholder)
    {
        flags |= (1u << 3u);
    }
    if (e.m_UnsafeShare)
    {
        flags |= (1u << 4u);
    }
    if (e.m_UnsafeTransfer)
    {
        flags |= (1u << 5u);
    }
    if (e.m_UnsafeReloadSafe)
    {
        flags |= (1u << 6u);
    }
    if (e.m_NotShare)
    {
        flags |= (1u << 7u);
    }
    if (e.m_NotTransfer)
    {
        flags |= (1u << 8u);
    }
    if (e.m_NotReloadSafe)
    {
        flags |= (1u << 9u);
    }
    if (e.m_NotCopy)
    {
        flags |= (1u << 10u);
    }
    if (e.m_PromisedCopy)
    {
        flags |= (1u << 11u);
    }
    if (e.m_PromisedPlain)
    {
        flags |= (1u << 12u);
    }
    if (e.m_ColonSingleTarget.HasValue())
    {
        flags |= (1u << 13u);
    }
    m_W.WriteU16(flags);
    m_W.WriteVarInt(e.m_ImportPhase);
    m_W.WriteSpan(e.m_Doc);
    m_W.WriteVarUint(e.m_ShareNeeds.size());
    for (const uint8_t k_X : e.m_ShareNeeds)
    {
        m_W.WriteU8(k_X);
    }
    m_W.WriteVarUint(e.m_TransferNeeds.size());
    for (const uint8_t k_X : e.m_TransferNeeds)
    {
        m_W.WriteU8(k_X);
    }
    m_W.WriteVarUint(e.m_ReloadSafeNeeds.size());
    for (const uint8_t k_X : e.m_ReloadSafeNeeds)
    {
        m_W.WriteU8(k_X);
    }
    if (e.m_NotShare)
    {
        m_W.WriteSpan(e.m_NotShareSpan);
    }
    if (e.m_NotTransfer)
    {
        m_W.WriteSpan(e.m_NotTransferSpan);
    }
    if (e.m_NotReloadSafe)
    {
        m_W.WriteSpan(e.m_NotReloadSafeSpan);
    }
    if (e.m_NotCopy)
    {
        m_W.WriteSpan(e.m_NotCopySpan);
    }
    if (e.m_PromisedCopy)
    {
        m_W.WriteSpan(e.m_PromisedCopySpan);
        m_W.WriteVarUint(e.m_CopyNeeds.size());
        for (const uint8_t k_X : e.m_CopyNeeds)
        {
            m_W.WriteU8(k_X);
        }
    }
    if (e.m_PromisedPlain)
    {
        m_W.WriteSpan(e.m_PromisedPlainSpan);
        m_W.WriteVarUint(e.m_PlainNeeds.size());
        for (const uint8_t k_X : e.m_PlainNeeds)
        {
            m_W.WriteU8(k_X);
        }
    }
    WriteCapFormulas(e.m_CapFormulas);
    if (e.m_ColonSingleTarget.HasValue())
    {
        WriteType(*e.m_ColonSingleTarget);
        m_W.WriteSpan(e.m_ColonSingleSpan);
    }
}

void AstWriter::WriteAssocType(const AssociatedType& a)
{
    m_W.WriteString(a.m_Name);
    WriteOptType(a.m_Type);
    m_W.WriteSpan(a.m_Span);
    WriteOptType(a.m_Resolved);
    m_W.WriteBool(a.m_Ref);
    m_W.WriteSpan(a.m_Doc);
    m_W.WriteVarUint(a.m_Head);
    WriteGenericParams(a.m_Bound);
    m_W.WriteBool(a.m_BoundResolved);
}

void AstWriter::WriteAssocConst(const AssociatedConst& c)
{
    m_W.WriteString(c.m_Name);
    WriteType(c.m_Type);
    m_W.WriteSpan(c.m_Span);
    m_W.WriteSpan(c.m_Doc);
    m_W.WriteVarUint(c.m_Head);
    WriteOptType(c.m_Resolved);
}

} // namespace Agni::SnapshotInternal
