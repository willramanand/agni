#include "cache/snapshot/SyntaxReaderInternal.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "cache/snapshot/SyntaxCodec.hpp"
#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"

namespace Agni::SyntaxCodecInternal
{

void AstDecoder::ReadReceiverView(ReceiverView& rv)
{
    rv.m_Active = m_R.ReadBool();
    const size_t k_N = m_R.Count(k_AstCodecMaxVecItems, 3);
    if (m_R.m_Failed)
    {
        return;
    }
    rv.m_Entries.resize(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        auto& e = rv.m_Entries[i];
        const size_t k_Fnn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        e.m_FieldNames.resize(k_Fnn);
        for (size_t j = 0; j < k_Fnn; ++j)
        {
            e.m_FieldNames[j] = m_R.ReadString();
        }
        const size_t k_Fin = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        e.m_FieldIndices.resize(k_Fin);
        for (size_t j = 0; j < k_Fin; ++j)
        {
            e.m_FieldIndices[j] = static_cast<size_t>(m_R.ReadVarUint());
        }
        e.m_Exclusive = m_R.ReadBool();
        e.m_Span = m_R.ReadSpan();
    }
}

void AstDecoder::ReadFunction(Function& f)
{
    f.m_Name = m_R.ReadString();
    f.m_LinkName = m_R.ReadString();
    ReadBuiltinAnns(f.m_Annotations);
    ReadUserAnns(f.m_UserAnnotations);
    f.m_InlineHint = m_R.ReadString();
    f.m_DestructorTarget = m_R.ReadString();
    f.m_BorrowFrom = m_R.ReadString();
    const size_t k_Bffn = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    f.m_BorrowFromFields.resize(k_Bffn);
    for (size_t i = 0; i < k_Bffn; ++i)
    {
        f.m_BorrowFromFields[i] = m_R.ReadString();
    }
    const size_t k_Bfn = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    f.m_BorrowField.resize(k_Bfn);
    for (size_t i = 0; i < k_Bfn; ++i)
    {
        f.m_BorrowField[i] = static_cast<size_t>(m_R.ReadVarUint());
    }
    const uint8_t k_AbiRaw = m_R.ReadU8();
    if (m_R.m_Failed || k_AbiRaw > static_cast<uint8_t>(Agni::Abi::VectorCall))
    {
        m_R.Fail();
        return;
    }
    f.m_Abi = static_cast<Agni::Abi>(k_AbiRaw);
    f.m_DynSlot = static_cast<int>(m_R.ReadVarInt());
    if (m_R.ReadBool())
    {
        f.m_BorrowSource = static_cast<size_t>(m_R.ReadVarUint());
    }
    const size_t k_Bfmn = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    f.m_BorrowFromMore.resize(k_Bfmn);
    for (size_t i = 0; i < k_Bfmn; ++i)
    {
        f.m_BorrowFromMore[i] = m_R.ReadString();
    }
    if (m_R.ReadBool())
    {
        const size_t k_Bsmn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        auto bsm = std::make_shared<std::vector<size_t>>(k_Bsmn);
        for (size_t i = 0; i < k_Bsmn; ++i)
        {
            (*bsm)[i] = static_cast<size_t>(m_R.ReadVarUint());
        }
        f.m_BorrowSourcesMore = std::move(bsm);
    }
    f.m_ReceiverViewSpan = m_R.ReadSpan();
    const size_t k_Rven = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    f.m_ReceiverViewEntries.resize(k_Rven);
    for (size_t i = 0; i < k_Rven; ++i)
    {
        f.m_ReceiverViewEntries[i] = m_R.ReadString();
    }
    ReadReceiverView(f.m_ExportedReceiverView);
    ReadReceiverView(f.m_InferredReceiverView);
    f.m_Span = m_R.ReadSpan();

    const uint64_t k_Flags = m_R.ReadVarUint();
    const auto k_GetBit = [&](unsigned bit) noexcept
    {
        return (k_Flags & (uint64_t{1} << bit)) != 0;
    };
    f.m_BorrowCarried = k_GetBit(0);
    f.m_CVariadic = k_GetBit(1);
    f.m_PublicSymbol = k_GetBit(2);
    f.m_Receiver = k_GetBit(3);
    f.m_LinearConsumer = k_GetBit(4);
    f.m_FreshLoan = k_GetBit(5);
    f.m_CarriedView = k_GetBit(6);
    f.m_ForeignSymbol = k_GetBit(7);
    f.m_ForeignTable = k_GetBit(8);
    f.m_StoreResult = k_GetBit(10);
    f.m_ScopedSpawn = k_GetBit(11);
    f.m_ScopeEntry = k_GetBit(12);
    f.m_ScopeBody = k_GetBit(13);
    f.m_UnsafeFunction = k_GetBit(14);
    f.m_ConstFn = k_GetBit(15);
    f.m_ConstReady = k_GetBit(16);
    f.m_PackageOnly = k_GetBit(17);
    f.m_NeverResult = k_GetBit(18);
    f.m_Instance = k_GetBit(19);
    f.m_BodyPortable = k_GetBit(20);
    f.m_SummarySkipped = k_GetBit(21);
    f.m_Poisoned = k_GetBit(22);
    f.m_SealedBuiltin = k_GetBit(23);
    f.m_Builtin = k_GetBit(24);
    f.m_DefaultBodyTemplate = k_GetBit(25);
    f.m_DefaultNeedsRecord = k_GetBit(26);
    f.m_DefaultNeedsEnum = k_GetBit(27);
    f.m_HasDefaultBody = k_GetBit(28);
    f.m_Placeholder = k_GetBit(29);
    f.m_PartialBody = k_GetBit(30);
    f.m_ExpressionBody = k_GetBit(31);
    f.m_Closure = k_GetBit(32);
    f.m_ClosureScanned = k_GetBit(33);
    f.m_ClosureRewritten = k_GetBit(34);
    f.m_ReceiverViewWritten = k_GetBit(35);
    f.m_Test = k_GetBit(36);
    f.m_TestSerial = k_GetBit(37);
    f.m_Bench = k_GetBit(38);
    f.m_PanicHook = k_GetBit(39);
    f.m_AsyncFunction = k_GetBit(40);
    f.m_InferClosureResult = k_GetBit(42);
    f.m_AssociatedSyntax = k_GetBit(43);
    const uint64_t k_RawReceiverMode = (k_Flags >> 44u) & 0x7u;
    if (k_RawReceiverMode > static_cast<uint64_t>(Function::WrittenReceiverMode::FieldView))
    {
        m_R.Fail();
        return;
    }
    f.m_WrittenReceiverMode = static_cast<Function::WrittenReceiverMode>(k_RawReceiverMode);
    f.m_AmbiguousColonQualifier = k_GetBit(47);

    const uint8_t k_CabiRaw = m_R.ReadU8();
    if (m_R.m_Failed || k_CabiRaw > static_cast<uint8_t>(Function::CAbi::Local))
    {
        m_R.Fail();
        return;
    }
    f.m_CAbi = static_cast<Function::CAbi>(k_CabiRaw);
    f.m_ReflectSlot = m_R.ReadU8();
    f.m_BuiltinSlot = m_R.ReadU8();
    if (m_R.m_Failed || f.m_ReflectSlot > k_ReflectItems.size() || f.m_BuiltinSlot > k_BuiltinRoles.size())
    {
        m_R.Fail();
        return;
    }

    const size_t k_Tfn = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    f.m_TargetFeatures.resize(k_Tfn);
    for (size_t i = 0; i < k_Tfn; ++i)
    {
        f.m_TargetFeatures[i] = m_R.ReadString();
    }
    const size_t k_Itfn = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    f.m_InheritedTargetFeatures.resize(k_Itfn);
    for (size_t i = 0; i < k_Itfn; ++i)
    {
        f.m_InheritedTargetFeatures[i] = m_R.ReadString();
    }
    ReadGenericParams(f.m_Generics);
    ReadGenericParams(f.m_OwnerBounds);
    f.m_OwnerBoundsSpan = m_R.ReadSpan();
    f.m_OwnerGenerics = static_cast<size_t>(m_R.ReadVarUint());
    ReadOptType(f.m_MethodType);
    if (m_R.ReadBool())
    {
        f.m_ConformanceStatement = static_cast<size_t>(m_R.ReadVarUint());
    }
    const size_t k_Ain = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    f.m_AlsoImplements.resize(k_Ain);
    for (size_t i = 0; i < k_Ain; ++i)
    {
        f.m_AlsoImplements[i] = static_cast<size_t>(m_R.ReadVarUint());
    }
    ReadOptType(f.m_ReceiverPath);
    ReadOptType(f.m_ConformanceQualifier);
    if (m_R.ReadBool())
    {
        const size_t k_Ban = m_R.Count(k_AstCodecMaxVecItems, 3);
        if (m_R.m_Failed)
        {
            return;
        }
        auto ba = std::make_shared<std::vector<Type>>(k_Ban);
        for (size_t i = 0; i < k_Ban; ++i)
        {
            ReadType((*ba)[i]);
            if (m_R.m_Failed)
            {
                return;
            }
        }
        f.m_BoundArguments = std::move(ba);
    }
    ReadType(f.m_Result);
    const size_t k_Pn = m_R.Count(k_AstCodecMaxVecItems, 6);
    if (m_R.m_Failed)
    {
        return;
    }
    f.m_Parameters.resize(k_Pn);
    for (size_t i = 0; i < k_Pn; ++i)
    {
        auto& p = f.m_Parameters[i];
        p.m_Name = m_R.ReadString();
        ReadType(p.m_Type);
        p.m_Span = m_R.ReadSpan();
        p.m_MutableBinding = m_R.ReadBool();
        p.m_Symbol = static_cast<int>(m_R.ReadVarInt());
        p.m_RawAddress = m_R.ReadBool();
        p.m_Params = m_R.ReadBool();
        const uint8_t k_Pflags = m_R.ReadU8();
        if (m_R.m_Failed || (k_Pflags & ~3u) != 0)
        {
            m_R.Fail();
            return;
        }
        p.m_Pinning = (k_Pflags & 1u) != 0;
        p.m_HasDefault = (k_Pflags & 2u) != 0;
        if (p.m_HasDefault)
        {
            p.m_DefaultSpan = m_R.ReadSpan();
            if (m_R.ReadBool())
            {
                p.m_DefaultExpr = ReadSharedExpr();
            }
        }
        if (m_R.m_Failed)
        {
            return;
        }
    }
    const size_t k_Rpn = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    f.m_ReplacesParameters.resize(k_Rpn);
    for (size_t i = 0; i < k_Rpn; ++i)
    {
        f.m_ReplacesParameters[i] = m_R.ReadBool();
    }
    const size_t k_Rsn = m_R.Count(k_AstCodecMaxVecItems, 2);
    if (m_R.m_Failed)
    {
        return;
    }
    f.m_ReplacementSpans.resize(k_Rsn);
    for (size_t i = 0; i < k_Rsn; ++i)
    {
        f.m_ReplacementSpans[i] = m_R.ReadSpan();
    }
    const size_t k_Rcn = m_R.Count(k_AstCodecMaxVecItems, 5);
    if (m_R.m_Failed)
    {
        return;
    }
    f.m_ReplacementCalls.resize(k_Rcn);
    for (size_t i = 0; i < k_Rcn; ++i)
    {
        f.m_ReplacementCalls[i].m_Callee = m_R.ReadString();
        f.m_ReplacementCalls[i].m_CalleeParameter = static_cast<size_t>(m_R.ReadVarUint());
        f.m_ReplacementCalls[i].m_Parameter = static_cast<size_t>(m_R.ReadVarUint());
        f.m_ReplacementCalls[i].m_Span = m_R.ReadSpan();
    }
    f.m_Body = ReadOptStmt();
    f.m_LazyBody = m_R.ReadSpan();
    ReadTargetPreds(f.m_TargetConditions);
    const size_t k_Con = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    f.m_ClosureOuter.resize(k_Con);
    for (size_t i = 0; i < k_Con; ++i)
    {
        f.m_ClosureOuter[i] = m_R.ReadString();
    }
    const size_t k_Cmn = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    f.m_ClosureMoves.resize(k_Cmn);
    for (size_t i = 0; i < k_Cmn; ++i)
    {
        f.m_ClosureMoves[i] = m_R.ReadString();
    }
    const size_t k_Ccn = m_R.Count(k_AstCodecMaxVecItems, 4);
    if (m_R.m_Failed)
    {
        return;
    }
    f.m_ClosureCaptures.resize(k_Ccn);
    for (size_t i = 0; i < k_Ccn; ++i)
    {
        auto& c = f.m_ClosureCaptures[i];
        c.m_Name = m_R.ReadString();
        const uint8_t k_Cbits = m_R.ReadU8();
        c.m_Assigned = (k_Cbits & (1u << 0u)) != 0;
        c.m_Receiver = (k_Cbits & (1u << 1u)) != 0;
        c.m_Called = (k_Cbits & (1u << 2u)) != 0;
        c.m_ByCopy = (k_Cbits & (1u << 3u)) != 0;
        c.m_WrittenThrough = (k_Cbits & (1u << 4u)) != 0;
        c.m_Moved = (k_Cbits & (1u << 5u)) != 0;
        c.m_Consumed = (k_Cbits & (1u << 6u)) != 0;
        if ((k_Cbits & (1u << 7u)) != 0)
        {
            c.m_Path = m_R.ReadString();
        }
        c.m_Reborrow = m_R.ReadU8();
        const size_t k_Mn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        c.m_Methods.resize(k_Mn);
        for (size_t j = 0; j < k_Mn; ++j)
        {
            c.m_Methods[j] = m_R.ReadString();
        }
        const size_t k_Psn = m_R.Count(k_AstCodecMaxVecItems, 2);
        if (m_R.m_Failed)
        {
            return;
        }
        c.m_Passed.resize(k_Psn);
        for (size_t j = 0; j < k_Psn; ++j)
        {
            c.m_Passed[j].first = m_R.ReadString();
            c.m_Passed[j].second = static_cast<size_t>(m_R.ReadVarUint());
        }
    }
    const size_t k_Pmn = m_R.Count(k_AstCodecMaxVecItems, 2);
    if (m_R.m_Failed)
    {
        return;
    }
    f.m_PartialMoves.resize(k_Pmn);
    for (size_t i = 0; i < k_Pmn; ++i)
    {
        f.m_PartialMoves[i].first = static_cast<int>(m_R.ReadVarInt());
        const size_t k_Idxn = m_R.Count(k_AstCodecMaxVecItems, 1);
        if (m_R.m_Failed)
        {
            return;
        }
        f.m_PartialMoves[i].second.resize(k_Idxn);
        for (size_t j = 0; j < k_Idxn; ++j)
        {
            f.m_PartialMoves[i].second[j] = static_cast<size_t>(m_R.ReadVarUint());
        }
    }
    f.m_Doc = m_R.ReadSpan();
    f.m_TestName = m_R.ReadString();
    f.m_TestPanics = m_R.ReadString();
    const size_t k_Ttn = m_R.Count(k_AstCodecMaxVecItems, 1);
    if (m_R.m_Failed)
    {
        return;
    }
    f.m_TestTags.resize(k_Ttn);
    for (size_t i = 0; i < k_Ttn; ++i)
    {
        f.m_TestTags[i] = m_R.ReadString();
    }
}

} // namespace Agni::SyntaxCodecInternal
