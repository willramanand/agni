#include "cache/snapshot/ModelReader.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/References.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"
#include "target.hpp"

namespace Agni::snapshot_internal {

void AstReader::ReadReceiverView(ReceiverView& rv) {
  rv.m_Active = r.ReadBool();
  const size_t n = r.Count(kMaxVecItems, 3);
  if (r.failed_) {
    return;
  }
  rv.m_Entries.resize(n);
  for (size_t i = 0; i < n; ++i) {
    auto& e = rv.m_Entries[i];
    const size_t fn = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.m_FieldNames.resize(fn);
    for (size_t j = 0; j < fn; ++j) {
      e.m_FieldNames[j] = r.ReadString();
    }
    const size_t fi = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.m_FieldIndices.resize(fi);
    for (size_t j = 0; j < fi; ++j) {
      e.m_FieldIndices[j] = static_cast<size_t>(r.ReadVarUint());
    }
    e.m_Exclusive = r.ReadBool();
    e.m_Span = r.ReadSpan();
  }
}

void AstReader::ReadFunction(Function& f, bool as_poll) {
  f.m_Name = r.ReadString();
  f.m_LinkName = r.ReadString();
  ReadBuiltinAnns(f.m_Annotations);
  ReadUserAnns(f.m_UserAnnotations);
  f.m_InlineHint = r.ReadString();
  f.m_DestructorTarget = r.ReadString();
  f.m_BorrowFrom = r.ReadString();
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.m_BorrowFromFields.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.m_BorrowFromFields[i] = r.ReadString();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.m_BorrowField.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.m_BorrowField[i] = static_cast<size_t>(r.ReadVarUint());
    }
  }
  const uint8_t abi = r.ReadU8();
  if (abi > static_cast<uint8_t>(Agni::Abi::VectorCall)) {
    r.Fail();
    return;
  }
  f.m_Abi = static_cast<Agni::Abi>(abi);
  f.m_DynSlot = static_cast<int>(r.ReadVarInt());
  if (r.ReadBool()) {
    f.m_BorrowSource = static_cast<size_t>(r.ReadVarUint());
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.m_BorrowFromMore.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.m_BorrowFromMore[i] = r.ReadString();
    }
  }
  if (r.ReadBool()) {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    auto bsm = std::make_shared<std::vector<size_t>>();
    bsm->resize(n);
    for (size_t i = 0; i < n; ++i) {
      (*bsm)[i] = static_cast<size_t>(r.ReadVarUint());
    }
    f.m_BorrowSourcesMore = std::move(bsm);
  }
  f.m_ReceiverViewSpan = r.ReadSpan();
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.m_ReceiverViewEntries.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.m_ReceiverViewEntries[i] = r.ReadString();
    }
  }
  ReadReceiverView(f.m_ExportedReceiverView);
  ReadReceiverView(f.m_InferredReceiverView);
  f.m_Span = r.ReadSpan();
  const uint64_t flags = r.ReadVarUint();
  auto get_bit = [&](unsigned bit) {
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
  // Ignore the former query bit (9), including in older snapshots.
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
  if ((as_poll && f.m_AsyncFunction) || get_bit(41)) {
    r.Fail();  // a poll is not an async fn; bit 41 (retired generator flag) is
               // never emitted
    return;
  }
  const uint8_t cabi = r.ReadU8();
  if (cabi > static_cast<uint8_t>(Function::CAbi::Local)) {
    r.Fail();
    return;
  }
  f.m_CAbi = static_cast<Function::CAbi>(cabi);
  f.m_StoreInto = ReadStorePlan();
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.m_TargetFeatures.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.m_TargetFeatures[i] = r.ReadString();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.m_InheritedTargetFeatures.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.m_InheritedTargetFeatures[i] = r.ReadString();
    }
  }
  ReadGenericParams(f.m_Generics);
  ReadGenericParams(f.m_OwnerBounds);
  f.m_OwnerBoundsSpan = r.ReadSpan();
  f.m_OwnerGenerics = static_cast<size_t>(r.ReadVarUint());
  ReadOptType(f.m_MethodType);
  if (r.ReadBool()) {
    f.m_ConformanceStatement = static_cast<size_t>(r.ReadVarUint());
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.m_AlsoImplements.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.m_AlsoImplements[i] = static_cast<size_t>(r.ReadVarUint());
    }
  }
  ReadOptType(f.m_ReceiverPath);
  ReadOptType(f.m_ConformanceQualifier);
  auto bi = ReadIfaceRef();
  auto di = ReadIfaceRef();
  auto dt = ReadFnRef();
  if (!bi.module_name.empty() || !di.module_name.empty() || dt.kind != 0) {
    if (fixups) {
      fixups->fn_ptrs.push_back(
          {&f, std::move(bi), std::move(di), std::move(dt)});
    } else {
      if (!bi.module_name.empty()) {
        f.m_BoundInterface = ResolveIface(bi).second;
        if (!f.m_BoundInterface) {
          r.Fail();
          return;
        }
      }
      if (!di.module_name.empty()) {
        f.m_DynInterface = ResolveIface(di).second;
        if (!f.m_DynInterface) {
          r.Fail();
          return;
        }
      }
      if (dt.kind != 0) {
        f.m_DefaultTemplate = ResolveFn(dt);
        if (!f.m_DefaultTemplate) {
          r.Fail();
          return;
        }
      }
    }
  }
  if (r.ReadBool()) {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    auto ba = std::make_shared<std::vector<Type>>();
    ba->resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadType((*ba)[i], false);
    }
    f.m_BoundArguments = std::move(ba);
  }
  ReadType(f.m_Result, false);
  {
    const size_t n = r.Count(kMaxVecItems, 5);
    if (r.failed_) {
      return;
    }
    f.m_Parameters.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& p = f.m_Parameters[i];
      p.m_Name = r.ReadString();
      ReadType(p.m_Type, false);
      p.m_Span = r.ReadSpan();
      p.m_MutableBinding = r.ReadBool();
      p.m_Symbol = static_cast<int>(r.ReadVarInt());
      p.m_RawAddress = r.ReadBool();
      p.m_Params = r.ReadBool();
      p.m_Pinning = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.m_ReplacesParameters.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.m_ReplacesParameters[i] = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 2);
    if (r.failed_) {
      return;
    }
    f.m_ReplacementSpans.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.m_ReplacementSpans[i] = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    f.m_ReplacementCalls.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& rc = f.m_ReplacementCalls[i];
      rc.m_Callee = r.ReadString();
      rc.m_CalleeParameter = static_cast<size_t>(r.ReadVarUint());
      rc.m_Parameter = static_cast<size_t>(r.ReadVarUint());
      rc.m_Span = r.ReadSpan();
    }
  }
  f.m_Body = ReadOptStmt();
  if (f.m_InferClosureResult &&
      (!f.m_Closure || !f.m_ExpressionBody || as_poll || f.m_AsyncFunction ||
       !f.m_Body || f.m_Body->m_Kind != Stmt::Kind::Block || f.m_Body->m_Statements.empty())) {
    r.Fail();
    return;
  }
  f.m_LazyBody = r.ReadSpan();
  ReadTargetPreds(f.m_TargetConditions);
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.m_ClosureOuter.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.m_ClosureOuter[i] = r.ReadString();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.m_ClosureMoves.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.m_ClosureMoves[i] = r.ReadString();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    f.m_ClosureCaptures.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& cap = f.m_ClosureCaptures[i];
      cap.m_Name = r.ReadString();
      const uint8_t cflags = r.ReadU8();
      cap.m_Assigned = (cflags & (1u << 0)) != 0;
      cap.m_Receiver = (cflags & (1u << 1)) != 0;
      cap.m_Called = (cflags & (1u << 2)) != 0;
      cap.m_ByCopy = (cflags & (1u << 3)) != 0;
      cap.m_WrittenThrough = (cflags & (1u << 4)) != 0;
      cap.m_Moved = (cflags & (1u << 5)) != 0;
      cap.m_Consumed = (cflags & (1u << 6)) != 0;
      cap.m_Reborrow = r.ReadU8();
      const size_t mn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      cap.m_Methods.resize(mn);
      for (size_t j = 0; j < mn; ++j) {
        cap.m_Methods[j] = r.ReadString();
      }
      const size_t pn = r.Count(kMaxVecItems, 2);
      if (r.failed_) {
        return;
      }
      cap.m_Passed.resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        cap.m_Passed[j].first = r.ReadString();
        cap.m_Passed[j].second = static_cast<size_t>(r.ReadVarUint());
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 2);
    if (r.failed_) {
      return;
    }
    f.m_PartialMoves.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.m_PartialMoves[i].first = static_cast<int>(r.ReadVarInt());
      const size_t pn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      f.m_PartialMoves[i].second.resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        f.m_PartialMoves[i].second[j] = static_cast<size_t>(r.ReadVarUint());
      }
    }
  }
  f.m_Doc = r.ReadSpan();
  f.m_TestName = r.ReadString();
  f.m_TestPanics = r.ReadString();
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.m_TestTags.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.m_TestTags[i] = r.ReadString();
    }
  }
  if (f.m_AsyncFunction && !as_poll) {
    // G5.0: the operation type (by name) + the inline poll; only unit blobs
    // carry module functions, so the pair always goes through the unit's
    // fixups.
    auto op = ReadStructRef();
    if (r.failed_ || op.env_name.empty() || !fixups) {
      r.Fail();
      return;
    }
    auto poll = std::make_unique<Function>();
    ReadFunction(*poll, true);
    if (r.failed_) {
      return;
    }
    // Lowering reads poll(self, cx) by position.
    if (poll->m_Parameters.size() < 2u) {
      r.Fail();
      return;
    }
    fixups->async_fns.push_back({&f, std::move(op), std::move(poll)});
  }
}

}  // namespace Agni::snapshot_internal
