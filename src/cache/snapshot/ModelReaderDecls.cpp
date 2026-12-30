#include "cache/snapshot/ModelReader.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/References.hpp"
#include "language/Capabilities.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/Span.hpp"

namespace Agni::SnapshotInternal
{

namespace
{
auto NamedAs(const Type& type, std::string_view name) -> bool
{
    return type.m_Form == Type::Form::Named && type.m_Name == name;
}
} // namespace

void AstReader::ReadField(Field& f)
{
    f.m_Name = m_R.ReadString();
    ReadType(f.m_Type, false);
    f.m_Span = m_R.ReadSpan();
    f.m_PublicSymbol = m_R.ReadBool();
    f.m_PackageOnly = m_R.ReadBool();
    f.m_Doc = m_R.ReadSpan();
    ReadBuiltinAnns(f.m_Annotations);
    ReadUserAnns(f.m_UserAnnotations);
    f.m_HasDefault = m_R.ReadBool();
}

void AstReader::ReadStructure(Structure& s, bool isProgramOwned, size_t structIdx, Unit* fallbackStdUnit)
{
    auto dtor = ReadFnRef();
    if (dtor.m_Kind != 0)
    {
        if (m_Fixups)
        {
            m_Fixups->m_StructDestructors.push_back({structIdx, std::move(dtor)});
        }
        else
        {
            s.m_Destructor = ResolveFn(dtor);
            if (!s.m_Destructor)
            {
                m_R.Fail();
                return;
            }
        }
    }
    auto gunit = ReadUnitRef();
    if (!gunit.m_ModuleName.empty())
    {
        if (m_Fixups)
        {
            m_Fixups->m_StructGenericUnits.push_back({structIdx, std::move(gunit)});
        }
        else
        {
            s.m_GenericUnit = ResolveUnit(gunit);
            if (!s.m_GenericUnit && fallbackStdUnit)
            {
                s.m_GenericUnit = fallbackStdUnit;
            }
            if (!s.m_GenericUnit)
            {
                m_R.Fail();
                return;
            }
        }
    }
    else if (!m_Fixups && fallbackStdUnit)
    {
        s.m_GenericUnit = fallbackStdUnit;
    }
    if (isProgramOwned)
    {
        const auto k_InstOf = ReadStructRef();
        if (!k_InstOf.m_ModuleName.empty())
        {
            s.m_InstanceOf = ResolveStruct(k_InstOf);
            if (!s.m_InstanceOf)
            {
                m_R.Fail();
                return;
            }
        }
    }
    s.m_InstanceDepth = static_cast<size_t>(m_R.ReadVarUint());
    auto cl = ReadFnRef();
    if (cl.m_Kind != 0)
    {
        if (m_Fixups)
        {
            m_Fixups->m_StructClosures.push_back({structIdx, std::move(cl)});
        }
        else
        {
            s.m_Closure = ResolveFn(cl);
            if (!s.m_Closure)
            {
                m_R.Fail();
                return;
            }
        }
    }
    // G5.0: an operation type's async fn + frame. Only program-table entries
    // (`closure_environments`, resolved live) are operation types; a unit
    // structure naming one is corrupt. The async fn is a module fn (kind 1) that
    // is async.
    const auto k_Afn = ReadFnRef();
    if (k_Afn.m_Kind != 0)
    {
        if (m_Fixups || k_Afn.m_Kind != 1)
        {
            m_R.Fail();
            return;
        }
        s.m_AsyncFn = ResolveFn(k_Afn);
        if (!s.m_AsyncFn || !s.m_AsyncFn->m_AsyncFunction)
        {
            m_R.Fail();
            return;
        }
    }
    {
        const uint64_t k_States = m_R.ReadVarUint();
        if (m_R.m_Failed || k_States > k_MaxVecItems)
        {
            m_R.Fail(); // a state per await: bounded like any count, before narrowing
            return;
        }
        s.m_AsyncStates = static_cast<size_t>(k_States);
    }
    {
        // Each slot is >= 3 bytes (three varints).
        const size_t k_N = m_R.Count(k_MaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        if ((k_N != 0 || s.m_AsyncStates != 0) && !s.m_AsyncFn)
        {
            m_R.Fail();
            return;
        }
        s.m_AsyncSlots.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            auto& slot = s.m_AsyncSlots[i];
            // Range-check every wire integer before narrowing it (G5.0 review N5).
            const int64_t k_Symbol = m_R.ReadVarInt();
            const uint64_t k_Value = m_R.ReadVarUint();
            const uint64_t k_Flag = m_R.ReadVarUint();
            if (m_R.m_Failed || k_Symbol < std::numeric_limits<int>::min() ||
                k_Symbol > std::numeric_limits<int>::max() || k_Value >= k_MaxVecItems || k_Flag > k_MaxVecItems)
            {
                m_R.Fail();
                return;
            }
            slot.m_Symbol = static_cast<int>(k_Symbol);
            slot.m_Value = static_cast<size_t>(k_Value);
            slot.m_Flag = k_Flag == 0 ? SIZE_MAX : static_cast<size_t>(k_Flag - 1);
        }
    }
    s.m_Span = m_R.ReadSpan();
    s.m_Doc = m_R.ReadSpan();
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 4);
        if (m_R.m_Failed)
        {
            return;
        }
        s.m_Fields.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            ReadField(s.m_Fields[i]);
        }
    }
    // Lowering indexes the frame's fields by slot: every slot names a field, a
    // laid-out frame starts with its `$state` u32, and a drop flag is a bool
    // (G5.0). (A generic fn's template op is never laid out: no slots, fields =
    // its parameters.)
    if (!s.m_AsyncSlots.empty() &&
        (s.m_Fields.empty() || s.m_Fields[0].m_Name != "$state" || !NamedAs(s.m_Fields[0].m_Type, "u32")))
    {
        m_R.Fail();
        return;
    }
    for (const auto& slot : s.m_AsyncSlots)
    {
        if (slot.m_Value == 0 || slot.m_Value >= s.m_Fields.size() ||
            (slot.m_Flag != SIZE_MAX && (slot.m_Flag == 0 || slot.m_Flag >= s.m_Fields.size() ||
                                         !NamedAs(s.m_Fields[slot.m_Flag].m_Type, "bool"))))
        {
            m_R.Fail();
            return;
        }
    }
    ReadGenericParams(s.m_Generics);
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        s.m_WrittenFields.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            ReadType(s.m_WrittenFields[i], false);
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        s.m_InstanceArgs.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            ReadType(s.m_InstanceArgs[i], false);
        }
    }
    ReadTargetPreds(s.m_TargetConditions);
    ReadBuiltinAnns(s.m_Annotations);
    ReadUserAnns(s.m_UserAnnotations);
    s.m_MetaAnnotationTargets = m_R.ReadU8();
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 4);
        if (m_R.m_Failed)
        {
            return;
        }
        s.m_CEnumMembers.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            s.m_CEnumMembers[i].m_Name = m_R.ReadString();
            s.m_CEnumMembers[i].m_Value = m_R.ReadString();
            s.m_CEnumMembers[i].m_Span = m_R.ReadSpan();
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        s.m_LinearConsumers.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            s.m_LinearConsumers[i] = m_R.ReadString();
        }
    }
    s.m_Name = m_R.ReadString();
    s.m_ModuleName = m_R.ReadString();
    ReadType(s.m_Type, true);
    const uint32_t k_Flags = static_cast<uint32_t>(m_R.ReadVarUint());
    s.m_PublicSymbol = (k_Flags & (1u << 0u)) != 0;
    s.m_Poisoned = (k_Flags & (1u << 1u)) != 0;
    s.m_Placeholder = (k_Flags & (1u << 2u)) != 0;
    s.m_CLayout = (k_Flags & (1u << 3u)) != 0;
    s.m_Reflect = (k_Flags & (1u << 4u)) != 0;
    s.m_CUnion = (k_Flags & (1u << 5u)) != 0;
    s.m_RefStruct = (k_Flags & (1u << 6u)) != 0;
    s.m_Tuple = (k_Flags & (1u << 7u)) != 0;
    s.m_Linear = (k_Flags & (1u << 8u)) != 0;
    s.m_ClosureMutable = (k_Flags & (1u << 9u)) != 0;
    s.m_ClosureOnce = (k_Flags & (1u << 10u)) != 0;
    s.m_Distinct = (k_Flags & (1u << 11u)) != 0;
    s.m_CEnum = (k_Flags & (1u << 12u)) != 0;
    s.m_COpaque = (k_Flags & (1u << 13u)) != 0;
    s.m_UnsafeShare = (k_Flags & (1u << 14u)) != 0;
    s.m_UnsafeTransfer = (k_Flags & (1u << 15u)) != 0;
    s.m_UnsafeReloadSafe = (k_Flags & (1u << 16u)) != 0;
    s.m_NotShare = (k_Flags & (1u << 17u)) != 0;
    s.m_NotTransfer = (k_Flags & (1u << 18u)) != 0;
    s.m_NotReloadSafe = (k_Flags & (1u << 19u)) != 0;
    s.m_NotCopy = (k_Flags & (1u << 20u)) != 0;
    s.m_PromisedCopy = (k_Flags & (1u << 21u)) != 0;
    s.m_PromisedPlain = (k_Flags & (1u << 22u)) != 0;
    s.m_RootMade = false;
    s.m_NonRootUsed = true;
    const auto k_ReadU8Vec = [&](std::vector<uint8_t>& v)
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        v.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            v[i] = m_R.ReadU8();
        }
    };
    k_ReadU8Vec(s.m_ShareNeeds);
    k_ReadU8Vec(s.m_TransferNeeds);
    k_ReadU8Vec(s.m_ReloadSafeNeeds);
    if (s.m_NotShare)
    {
        s.m_NotShareSpan = m_R.ReadSpan();
    }
    if (s.m_NotTransfer)
    {
        s.m_NotTransferSpan = m_R.ReadSpan();
    }
    if (s.m_NotReloadSafe)
    {
        s.m_NotReloadSafeSpan = m_R.ReadSpan();
    }
    if (s.m_NotCopy)
    {
        s.m_NotCopySpan = m_R.ReadSpan();
    }
    if (s.m_PromisedCopy)
    {
        s.m_PromisedCopySpan = m_R.ReadSpan();
        k_ReadU8Vec(s.m_CopyNeeds);
        if (!s.m_CopyNeeds.empty() && s.m_CopyNeeds.size() > s.m_Generics.size())
        {
            m_R.Fail();
            return;
        }
    }
    if (s.m_PromisedPlain)
    {
        s.m_PromisedPlainSpan = m_R.ReadSpan();
        k_ReadU8Vec(s.m_PlainNeeds);
        if (!s.m_PlainNeeds.empty() && s.m_PlainNeeds.size() > s.m_Generics.size())
        {
            m_R.Fail();
            return;
        }
    }
    ReadCapFormulas(s.m_CapFormulas, s.m_Generics.size());
    s.m_SnapshotHydrated = true;
}

void AstReader::ReadCapFormulas(CapFormulas& f, size_t paramCount)
{
    const bool k_Valid = m_R.ReadBool();
    if (m_R.m_Failed || !k_Valid)
    {
        f = {};
        return;
    }
    const size_t k_NodeCount = m_R.Count(k_MaxVecItems, 4);
    if (m_R.m_Failed || k_NodeCount < 2)
    {
        m_R.Fail();
        return;
    }
    const auto k_G = std::make_shared<CapFormulaGraph>();
    std::vector<uint32_t> localToId(k_NodeCount, 0);
    std::vector<uint32_t> depth(k_NodeCount, 0);
    localToId[0] = CapFormulaGraph::k_False;
    localToId[1] = CapFormulaGraph::k_True;
    for (size_t i = 2; i < k_NodeCount; ++i)
    {
        const uint8_t k_Op = m_R.ReadU8();
        const uint8_t k_Prop = m_R.ReadU8();
        const uint64_t k_ParamIdx = m_R.ReadVarUint();
        const uint64_t k_Lhs = m_R.ReadVarUint();
        const uint64_t k_Rhs = m_R.ReadVarUint();
        if (m_R.m_Failed || k_Op <= static_cast<uint8_t>(CapFormulaNode::Op::ConstTrue) ||
            k_Op > static_cast<uint8_t>(CapFormulaNode::Op::Or))
        {
            m_R.Fail();
            return;
        }
        const auto k_NodeOp = static_cast<CapFormulaNode::Op>(k_Op);
        switch (k_NodeOp)
        {
        case CapFormulaNode::Op::ConstFalse:
        case CapFormulaNode::Op::ConstTrue:
            m_R.Fail();
            return;
        case CapFormulaNode::Op::Param:
            if (k_ParamIdx >= paramCount || k_ParamIdx > std::numeric_limits<uint16_t>::max() ||
                k_Prop >= k_CapPropCount || k_Lhs != 0 || k_Rhs != 0)
            {
                m_R.Fail();
                return;
            }
            localToId[i] = k_G->MakeParam(static_cast<uint16_t>(k_ParamIdx), static_cast<CapProp>(k_Prop));
            break;
        case CapFormulaNode::Op::ParamIsOptional:
        case CapFormulaNode::Op::ParamNotOptional:
            if (k_ParamIdx >= paramCount || k_ParamIdx > std::numeric_limits<uint16_t>::max() || k_Prop != 0 ||
                k_Lhs != 0 || k_Rhs != 0)
            {
                m_R.Fail();
                return;
            }
            localToId[i] =
                k_G->MakeParamOpt(static_cast<uint16_t>(k_ParamIdx), k_NodeOp == CapFormulaNode::Op::ParamIsOptional);
            break;
        case CapFormulaNode::Op::ParamNotLinear:
            if (k_ParamIdx >= paramCount || k_ParamIdx > std::numeric_limits<uint16_t>::max() || k_Prop != 0 ||
                k_Lhs != 0 || k_Rhs != 0)
            {
                m_R.Fail();
                return;
            }
            localToId[i] = k_G->MakeParamNotLinear(static_cast<uint16_t>(k_ParamIdx));
            break;
        case CapFormulaNode::Op::And:
            if (k_ParamIdx != 0 || k_Prop != 0 || k_Lhs >= i || k_Rhs >= i)
            {
                m_R.Fail();
                return;
            }
            depth[i] = 1 + std::max(depth[k_Lhs], depth[k_Rhs]);
            if (depth[i] > k_StdSnapshotMaxDepth)
            {
                m_R.Fail();
                return;
            }
            localToId[i] = k_G->MakeAnd(localToId[k_Lhs], localToId[k_Rhs]);
            break;
        case CapFormulaNode::Op::Or:
            if (k_ParamIdx != 0 || k_Prop != 0 || k_Lhs >= i || k_Rhs >= i)
            {
                m_R.Fail();
                return;
            }
            depth[i] = 1 + std::max(depth[k_Lhs], depth[k_Rhs]);
            if (depth[i] > k_StdSnapshotMaxDepth)
            {
                m_R.Fail();
                return;
            }
            localToId[i] = k_G->MakeOr(localToId[k_Lhs], localToId[k_Rhs]);
            break;
        default:
            m_R.Fail();
            return;
        }
    }
    f.m_Graph = k_G;
    for (size_t p = 0; p < k_CapPropCount; ++p)
    {
        const uint64_t k_Root = m_R.ReadVarUint();
        if (m_R.m_Failed || k_Root >= k_NodeCount)
        {
            m_R.Fail();
            f = {};
            return;
        }
        f.m_Props[p] = localToId[k_Root];
    }
    f.m_Valid = true;
}

void AstReader::ReadEnumeration(Enumeration& e, bool isProgramOwned, size_t enumIdx)
{
    e.m_Name = m_R.ReadString();
    e.m_ModuleName = m_R.ReadString();
    ReadType(e.m_Type, true);
    e.m_Span = m_R.ReadSpan();
    e.m_PublicSymbol = m_R.ReadBool();
    ReadOptType(e.m_ReprType);
    e.m_ReprSpan = m_R.ReadSpan();
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 4);
        if (m_R.m_Failed)
        {
            return;
        }
        e.m_Variants.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            auto& v = e.m_Variants[i];
            v.m_Name = m_R.ReadString();
            v.m_Span = m_R.ReadSpan();
            const size_t k_Fn = m_R.Count(k_MaxVecItems, 4);
            if (m_R.m_Failed)
            {
                return;
            }
            v.m_Fields.resize(k_Fn);
            for (size_t j = 0; j < k_Fn; ++j)
            {
                ReadField(v.m_Fields[j]);
            }
            v.m_Doc = m_R.ReadSpan();
            v.m_Wraps = m_R.ReadBool();
            ReadTargetPreds(v.m_TargetConditions);
            v.m_Inactive = m_R.ReadBool();
            ReadUserAnns(v.m_UserAnnotations);
            if (auto ex =
                    [&]
                {
                    const AstArenaPauseGuard k_Pause;
                    return ReadOptExpr();
                }())
            {
                v.m_Discriminant = ToSharedExpr(std::move(ex));
            }
            v.m_HasDiscriminant = m_R.ReadBool();
            v.m_DiscriminantValue = m_R.ReadWide();
        }
    }
    ReadBuiltinAnns(e.m_Annotations);
    ReadUserAnns(e.m_UserAnnotations);
    ReadGenericParams(e.m_Generics);
    auto gunit = ReadUnitRef();
    if (!gunit.m_ModuleName.empty())
    {
        if (m_Fixups)
        {
            m_Fixups->m_EnumGenericUnits.push_back({enumIdx, std::move(gunit)});
        }
        else
        {
            e.m_GenericUnit = ResolveUnit(gunit);
            if (!e.m_GenericUnit)
            {
                m_R.Fail();
                return;
            }
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        e.m_WrittenFields.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            const size_t k_Fn = m_R.Count(k_MaxVecItems, 3);
            if (m_R.m_Failed)
            {
                return;
            }
            e.m_WrittenFields[i].resize(k_Fn);
            for (size_t j = 0; j < k_Fn; ++j)
            {
                ReadType(e.m_WrittenFields[i][j], false);
            }
        }
    }
    if (isProgramOwned)
    {
        const auto k_InstOf = ReadEnumRef();
        if (!k_InstOf.m_ModuleName.empty())
        {
            e.m_InstanceOf = ResolveEnum(k_InstOf);
            if (!e.m_InstanceOf)
            {
                m_R.Fail();
                return;
            }
        }
    }
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        e.m_InstanceArgs.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            ReadType(e.m_InstanceArgs[i], false);
        }
    }
    e.m_InstanceDepth = static_cast<size_t>(m_R.ReadVarUint());
    auto dtor = ReadFnRef();
    if (dtor.m_Kind != 0)
    {
        if (m_Fixups)
        {
            m_Fixups->m_EnumDestructors.push_back({enumIdx, std::move(dtor)});
        }
        else
        {
            e.m_Destructor = ResolveFn(dtor);
            if (!e.m_Destructor)
            {
                m_R.Fail();
                return;
            }
        }
    }
    ReadTargetPreds(e.m_TargetConditions);
    const uint16_t k_Flags = m_R.ReadU16();
    e.m_RefEnum = (k_Flags & (1u << 0u)) != 0;
    e.m_Linear = (k_Flags & (1u << 1u)) != 0;
    e.m_Poisoned = (k_Flags & (1u << 2u)) != 0;
    e.m_Placeholder = (k_Flags & (1u << 3u)) != 0;
    e.m_UnsafeShare = (k_Flags & (1u << 4u)) != 0;
    e.m_UnsafeTransfer = (k_Flags & (1u << 5u)) != 0;
    e.m_UnsafeReloadSafe = (k_Flags & (1u << 6u)) != 0;
    e.m_NotShare = (k_Flags & (1u << 7u)) != 0;
    e.m_NotTransfer = (k_Flags & (1u << 8u)) != 0;
    e.m_NotReloadSafe = (k_Flags & (1u << 9u)) != 0;
    e.m_NotCopy = (k_Flags & (1u << 10u)) != 0;
    e.m_PromisedCopy = (k_Flags & (1u << 11u)) != 0;
    e.m_PromisedPlain = (k_Flags & (1u << 12u)) != 0;
    const bool k_HasColonSingle = (k_Flags & (1u << 13u)) != 0;
    e.m_RootMade = false;
    e.m_NonRootUsed = true;
    e.m_ImportPhase = static_cast<int>(m_R.ReadVarInt());
    e.m_Reclaim = false;
    e.m_RootSeen = false;
    e.m_PostCheckOnly = false;
    e.m_Doc = m_R.ReadSpan();
    const auto k_ReadU8Vec = [&](std::vector<uint8_t>& v)
    {
        const size_t k_N = m_R.Count(k_MaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        v.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            v[i] = m_R.ReadU8();
        }
    };
    k_ReadU8Vec(e.m_ShareNeeds);
    k_ReadU8Vec(e.m_TransferNeeds);
    k_ReadU8Vec(e.m_ReloadSafeNeeds);
    if (e.m_NotShare)
    {
        e.m_NotShareSpan = m_R.ReadSpan();
    }
    if (e.m_NotTransfer)
    {
        e.m_NotTransferSpan = m_R.ReadSpan();
    }
    if (e.m_NotReloadSafe)
    {
        e.m_NotReloadSafeSpan = m_R.ReadSpan();
    }
    if (e.m_NotCopy)
    {
        e.m_NotCopySpan = m_R.ReadSpan();
    }
    if (e.m_PromisedCopy)
    {
        e.m_PromisedCopySpan = m_R.ReadSpan();
        k_ReadU8Vec(e.m_CopyNeeds);
        if (!e.m_CopyNeeds.empty() && e.m_CopyNeeds.size() > e.m_Generics.size())
        {
            m_R.Fail();
            return;
        }
    }
    if (e.m_PromisedPlain)
    {
        e.m_PromisedPlainSpan = m_R.ReadSpan();
        k_ReadU8Vec(e.m_PlainNeeds);
        if (!e.m_PlainNeeds.empty() && e.m_PlainNeeds.size() > e.m_Generics.size())
        {
            m_R.Fail();
            return;
        }
    }
    ReadCapFormulas(e.m_CapFormulas, e.m_Generics.size());
    if (k_HasColonSingle)
    {
        Type colonSingle;
        ReadType(colonSingle, false);
        e.m_ColonSingleTarget = std::move(colonSingle);
        e.m_ColonSingleSpan = m_R.ReadSpan();
    }
    e.m_SnapshotHydrated = true;
}

void AstReader::ReadAssocType(AssociatedType& a)
{
    a.m_Name = m_R.ReadString();
    ReadOptType(a.m_Type);
    a.m_Span = m_R.ReadSpan();
    ReadOptType(a.m_Resolved);
    a.m_Ref = m_R.ReadBool();
    a.m_Doc = m_R.ReadSpan();
    a.m_Head = static_cast<size_t>(m_R.ReadVarUint());
    ReadGenericParams(a.m_Bound);
    a.m_BoundResolved = m_R.ReadBool();
}

void AstReader::ReadAssocConst(AssociatedConst& c)
{
    c.m_Name = m_R.ReadString();
    ReadType(c.m_Type, false);
    c.m_Span = m_R.ReadSpan();
    c.m_Doc = m_R.ReadSpan();
    c.m_Head = static_cast<size_t>(m_R.ReadVarUint());
    ReadOptType(c.m_Resolved);
}

} // namespace Agni::SnapshotInternal
