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

namespace Agni::syntax_codec_internal {

void AstDecoder::ReadReceiverView(ReceiverView& rv) {
  rv.m_Active = r.ReadBool();
  const size_t n = r.Count(kAstCodecMaxVecItems, 3);
  if (r.failed_) {
    return;
  }
  rv.m_Entries.resize(n);
  for (size_t i = 0; i < n; ++i) {
    auto& e = rv.m_Entries[i];
    const size_t fnn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.m_FieldNames.resize(fnn);
    for (size_t j = 0; j < fnn; ++j) {
      e.m_FieldNames[j] = r.ReadString();
    }
    const size_t fin = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.m_FieldIndices.resize(fin);
    for (size_t j = 0; j < fin; ++j) {
      e.m_FieldIndices[j] = static_cast<size_t>(r.ReadVarUint());
    }
    e.m_Exclusive = r.ReadBool();
    e.m_Span = r.ReadSpan();
  }
}

void AstDecoder::ReadFunction(Function& f) {
  f.m_Name = r.ReadString();
  f.m_LinkName = r.ReadString();
  ReadBuiltinAnns(f.m_Annotations);
  ReadUserAnns(f.m_UserAnnotations);
  f.m_InlineHint = r.ReadString();
  f.m_DestructorTarget = r.ReadString();
  f.m_BorrowFrom = r.ReadString();
  const size_t bffn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.m_BorrowFromFields.resize(bffn);
  for (size_t i = 0; i < bffn; ++i) {
    f.m_BorrowFromFields[i] = r.ReadString();
  }
  const size_t bfn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.m_BorrowField.resize(bfn);
  for (size_t i = 0; i < bfn; ++i) {
    f.m_BorrowField[i] = static_cast<size_t>(r.ReadVarUint());
  }
  const uint8_t abi_raw = r.ReadU8();
  if (r.failed_ || abi_raw > static_cast<uint8_t>(Agni::Abi::VectorCall)) {
    r.Fail();
    return;
  }
  f.m_Abi = static_cast<Agni::Abi>(abi_raw);
  f.m_DynSlot = static_cast<int>(r.ReadVarInt());
  if (r.ReadBool()) {
    f.m_BorrowSource = static_cast<size_t>(r.ReadVarUint());
  }
  const size_t bfmn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.m_BorrowFromMore.resize(bfmn);
  for (size_t i = 0; i < bfmn; ++i) {
    f.m_BorrowFromMore[i] = r.ReadString();
  }
  if (r.ReadBool()) {
    const size_t bsmn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    auto bsm = std::make_shared<std::vector<size_t>>(bsmn);
    for (size_t i = 0; i < bsmn; ++i) {
      (*bsm)[i] = static_cast<size_t>(r.ReadVarUint());
    }
    f.m_BorrowSourcesMore = std::move(bsm);
  }
  f.m_ReceiverViewSpan = r.ReadSpan();
  const size_t rven = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.m_ReceiverViewEntries.resize(rven);
  for (size_t i = 0; i < rven; ++i) {
    f.m_ReceiverViewEntries[i] = r.ReadString();
  }
  ReadReceiverView(f.m_ExportedReceiverView);
  ReadReceiverView(f.m_InferredReceiverView);
  f.m_Span = r.ReadSpan();

  const uint64_t flags = r.ReadVarUint();
  auto get_bit = [&](unsigned bit) noexcept {
    return (flags & (uint64_t{1} << bit)) != 0;
  };
  f.m_BorrowCarried = get_bit(0);
  f.m_CVariadic = get_bit(1);
  f.m_PublicSymbol = get_bit(2);
  f.m_Receiver = get_bit(3);
  f.m_LinearConsumer = get_bit(4);
  f.m_FreshLoan = get_bit(5);
  f.m_CarriedView = get_bit(6);
  f.m_ForeignSymbol = get_bit(7);
  f.m_ForeignTable = get_bit(8);
  f.m_StoreResult = get_bit(10);
  f.m_ScopedSpawn = get_bit(11);
  f.m_ScopeEntry = get_bit(12);
  f.m_ScopeBody = get_bit(13);
  f.m_UnsafeFunction = get_bit(14);
  f.m_ConstFn = get_bit(15);
  f.m_ConstReady = get_bit(16);
  f.m_PackageOnly = get_bit(17);
  f.m_NeverResult = get_bit(18);
  f.m_Instance = get_bit(19);
  f.m_BodyPortable = get_bit(20);
  f.m_SummarySkipped = get_bit(21);
  f.m_Poisoned = get_bit(22);
  f.m_SealedBuiltin = get_bit(23);
  f.m_Builtin = get_bit(24);
  f.m_DefaultBodyTemplate = get_bit(25);
  f.m_DefaultNeedsRecord = get_bit(26);
  f.m_DefaultNeedsEnum = get_bit(27);
  f.m_HasDefaultBody = get_bit(28);
  f.m_Placeholder = get_bit(29);
  f.m_PartialBody = get_bit(30);
  f.m_ExpressionBody = get_bit(31);
  f.m_Closure = get_bit(32);
  f.m_ClosureScanned = get_bit(33);
  f.m_ClosureRewritten = get_bit(34);
  f.m_ReceiverViewWritten = get_bit(35);
  f.m_Test = get_bit(36);
  f.m_TestSerial = get_bit(37);
  f.m_Bench = get_bit(38);
  f.m_PanicHook = get_bit(39);
  f.m_AsyncFunction = get_bit(40);
  f.m_InferClosureResult = get_bit(42);

  const uint8_t cabi_raw = r.ReadU8();
  if (r.failed_ || cabi_raw > static_cast<uint8_t>(Function::CAbi::Local)) {
    r.Fail();
    return;
  }
  f.m_CAbi = static_cast<Function::CAbi>(cabi_raw);
  f.m_ReflectSlot = r.ReadU8();
  f.m_BuiltinSlot = r.ReadU8();
  if (r.failed_ || f.m_ReflectSlot > k_ReflectItems.size() ||
      f.m_BuiltinSlot > k_BuiltinRoles.size()) {
    r.Fail();
    return;
  }

  const size_t tfn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.m_TargetFeatures.resize(tfn);
  for (size_t i = 0; i < tfn; ++i) {
    f.m_TargetFeatures[i] = r.ReadString();
  }
  const size_t itfn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.m_InheritedTargetFeatures.resize(itfn);
  for (size_t i = 0; i < itfn; ++i) {
    f.m_InheritedTargetFeatures[i] = r.ReadString();
  }
  ReadGenericParams(f.m_Generics);
  ReadGenericParams(f.m_OwnerBounds);
  f.m_OwnerBoundsSpan = r.ReadSpan();
  f.m_OwnerGenerics = static_cast<size_t>(r.ReadVarUint());
  ReadOptType(f.m_MethodType);
  if (r.ReadBool()) {
    f.m_ConformanceStatement = static_cast<size_t>(r.ReadVarUint());
  }
  const size_t ain = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.m_AlsoImplements.resize(ain);
  for (size_t i = 0; i < ain; ++i) {
    f.m_AlsoImplements[i] = static_cast<size_t>(r.ReadVarUint());
  }
  ReadOptType(f.m_ReceiverPath);
  ReadOptType(f.m_ConformanceQualifier);
  if (r.ReadBool()) {
    const size_t ban = r.Count(kAstCodecMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    auto ba = std::make_shared<std::vector<Type>>(ban);
    for (size_t i = 0; i < ban; ++i) {
      ReadType((*ba)[i]);
      if (r.failed_) {
        return;
      }
    }
    f.m_BoundArguments = std::move(ba);
  }
  ReadType(f.m_Result);
  const size_t pn = r.Count(kAstCodecMaxVecItems, 6);
  if (r.failed_) {
    return;
  }
  f.m_Parameters.resize(pn);
  for (size_t i = 0; i < pn; ++i) {
    auto& p = f.m_Parameters[i];
    p.m_Name = r.ReadString();
    ReadType(p.m_Type);
    p.m_Span = r.ReadSpan();
    p.m_MutableBinding = r.ReadBool();
    p.m_Symbol = static_cast<int>(r.ReadVarInt());
    p.m_RawAddress = r.ReadBool();
    p.m_Params = r.ReadBool();
    p.m_Pinning = r.ReadBool();
    if (r.failed_) {
      return;
    }
  }
  const size_t rpn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.m_ReplacesParameters.resize(rpn);
  for (size_t i = 0; i < rpn; ++i) {
    f.m_ReplacesParameters[i] = r.ReadBool();
  }
  const size_t rsn = r.Count(kAstCodecMaxVecItems, 2);
  if (r.failed_) {
    return;
  }
  f.m_ReplacementSpans.resize(rsn);
  for (size_t i = 0; i < rsn; ++i) {
    f.m_ReplacementSpans[i] = r.ReadSpan();
  }
  const size_t rcn = r.Count(kAstCodecMaxVecItems, 5);
  if (r.failed_) {
    return;
  }
  f.m_ReplacementCalls.resize(rcn);
  for (size_t i = 0; i < rcn; ++i) {
    f.m_ReplacementCalls[i].m_Callee = r.ReadString();
    f.m_ReplacementCalls[i].m_CalleeParameter =
        static_cast<size_t>(r.ReadVarUint());
    f.m_ReplacementCalls[i].m_Parameter = static_cast<size_t>(r.ReadVarUint());
    f.m_ReplacementCalls[i].m_Span = r.ReadSpan();
  }
  f.m_Body = ReadOptStmt();
  f.m_LazyBody = r.ReadSpan();
  ReadTargetPreds(f.m_TargetConditions);
  const size_t con = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.m_ClosureOuter.resize(con);
  for (size_t i = 0; i < con; ++i) {
    f.m_ClosureOuter[i] = r.ReadString();
  }
  const size_t cmn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.m_ClosureMoves.resize(cmn);
  for (size_t i = 0; i < cmn; ++i) {
    f.m_ClosureMoves[i] = r.ReadString();
  }
  const size_t ccn = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  f.m_ClosureCaptures.resize(ccn);
  for (size_t i = 0; i < ccn; ++i) {
    auto& c = f.m_ClosureCaptures[i];
    c.m_Name = r.ReadString();
    const uint8_t cbits = r.ReadU8();
    c.m_Assigned = (cbits & (1u << 0)) != 0;
    c.m_Receiver = (cbits & (1u << 1)) != 0;
    c.m_Called = (cbits & (1u << 2)) != 0;
    c.m_ByCopy = (cbits & (1u << 3)) != 0;
    c.m_WrittenThrough = (cbits & (1u << 4)) != 0;
    c.m_Moved = (cbits & (1u << 5)) != 0;
    c.m_Consumed = (cbits & (1u << 6)) != 0;
    c.m_Reborrow = r.ReadU8();
    const size_t mn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    c.m_Methods.resize(mn);
    for (size_t j = 0; j < mn; ++j) {
      c.m_Methods[j] = r.ReadString();
    }
    const size_t psn = r.Count(kAstCodecMaxVecItems, 2);
    if (r.failed_) {
      return;
    }
    c.m_Passed.resize(psn);
    for (size_t j = 0; j < psn; ++j) {
      c.m_Passed[j].first = r.ReadString();
      c.m_Passed[j].second = static_cast<size_t>(r.ReadVarUint());
    }
  }
  const size_t pmn = r.Count(kAstCodecMaxVecItems, 2);
  if (r.failed_) {
    return;
  }
  f.m_PartialMoves.resize(pmn);
  for (size_t i = 0; i < pmn; ++i) {
    f.m_PartialMoves[i].first = static_cast<int>(r.ReadVarInt());
    const size_t idxn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.m_PartialMoves[i].second.resize(idxn);
    for (size_t j = 0; j < idxn; ++j) {
      f.m_PartialMoves[i].second[j] = static_cast<size_t>(r.ReadVarUint());
    }
  }
  f.m_Doc = r.ReadSpan();
  f.m_TestName = r.ReadString();
  f.m_TestPanics = r.ReadString();
  const size_t ttn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.m_TestTags.resize(ttn);
  for (size_t i = 0; i < ttn; ++i) {
    f.m_TestTags[i] = r.ReadString();
  }
}

}  // namespace Agni::syntax_codec_internal
