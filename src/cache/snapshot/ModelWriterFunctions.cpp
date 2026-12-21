#include "cache/snapshot/ModelWriter.hpp"

#include <cstddef>
#include <cstdint>

#include "cache/snapshot/Binary.hpp"
#include "model/Function.hpp"

namespace Agni::snapshot_internal {

void AstWriter::WriteReceiverView(const ReceiverView& rv) {
  w.WriteBool(rv.m_Active);
  w.WriteVarUint(rv.m_Entries.size());
  for (const auto& e : rv.m_Entries) {
    w.WriteVarUint(e.m_FieldNames.size());
    for (const auto& fn : e.m_FieldNames) {
      w.WriteString(fn);
    }
    w.WriteVarUint(e.m_FieldIndices.size());
    for (const size_t fi : e.m_FieldIndices) {
      w.WriteVarUint(fi);
    }
    w.WriteBool(e.m_Exclusive);
    w.WriteSpan(e.m_Span);
  }
}

void AstWriter::WriteFunction(const Function& f, bool as_poll) {
  // G5.0: an `async fn` carries its operation type (by name: it lives in
  // `closure_environments`) and its poll inline; any other async wiring is
  // unencodable.
  const bool wired =
      f.m_AsyncFunction && f.m_AsyncOp && f.m_AsyncPoll && !f.m_AsyncBody;
  if (as_poll
          ? (!f.m_AsyncBody || f.m_AsyncFunction || f.m_AsyncOp || f.m_AsyncPoll)
          : (f.m_AsyncFunction ? !wired
                              : (f.m_AsyncOp || f.m_AsyncPoll || f.m_AsyncBody))) {
    ok = false;
    return;
  }
  w.WriteString(f.m_Name);
  w.WriteString(f.m_LinkName);
  WriteBuiltinAnns(f.m_Annotations);
  WriteUserAnns(f.m_UserAnnotations);
  w.WriteString(f.m_InlineHint);
  w.WriteString(f.m_DestructorTarget);
  w.WriteString(f.m_BorrowFrom);
  w.WriteVarUint(f.m_BorrowFromFields.size());
  for (const auto& s : f.m_BorrowFromFields) {
    w.WriteString(s);
  }
  w.WriteVarUint(f.m_BorrowField.size());
  for (const size_t x : f.m_BorrowField) {
    w.WriteVarUint(x);
  }
  w.WriteU8(static_cast<uint8_t>(f.m_Abi));
  w.WriteVarInt(f.m_DynSlot);
  w.WriteBool(f.m_BorrowSource.has_value());
  if (f.m_BorrowSource) {
    w.WriteVarUint(*f.m_BorrowSource);
  }
  w.WriteVarUint(f.m_BorrowFromMore.size());
  for (const auto& s : f.m_BorrowFromMore) {
    w.WriteString(s);
  }
  w.WriteBool(f.m_BorrowSourcesMore != nullptr);
  if (f.m_BorrowSourcesMore) {
    w.WriteVarUint(f.m_BorrowSourcesMore->size());
    for (const size_t x : *f.m_BorrowSourcesMore) {
      w.WriteVarUint(x);
    }
  }
  w.WriteSpan(f.m_ReceiverViewSpan);
  w.WriteVarUint(f.m_ReceiverViewEntries.size());
  for (const auto& s : f.m_ReceiverViewEntries) {
    w.WriteString(s);
  }
  WriteReceiverView(f.m_ExportedReceiverView);
  WriteReceiverView(f.m_InferredReceiverView);
  w.WriteSpan(f.m_Span);
  uint64_t flags = 0;
  auto set_bit = [&](unsigned bit, bool v) {
    if (v) {
      flags |= (uint64_t{1} << bit);
    }
  };
  set_bit(0, f.m_BorrowCarried);
  set_bit(1, f.m_CVariadic);
  set_bit(2, f.m_PublicSymbol);
  set_bit(3, f.m_Receiver);
  set_bit(4, f.m_LinearConsumer);
  set_bit(5, f.m_FreshLoan);
  set_bit(6, f.m_CarriedView);
  set_bit(7, f.m_ForeignSymbol);
  set_bit(8, f.m_ForeignTable);
  // Bit 9 retired. Reflection roles are rebound from source annotations.
  set_bit(10, f.m_StoreResult);
  set_bit(11, f.m_ScopedSpawn);
  set_bit(12, f.m_ScopeEntry);
  set_bit(13, f.m_ScopeBody);
  set_bit(14, f.m_UnsafeFunction);
  set_bit(15, f.m_ConstFn);
  set_bit(16, f.m_ConstReady);
  set_bit(17, f.m_PackageOnly);
  set_bit(18, f.m_NeverResult);
  set_bit(19, f.m_Instance);
  set_bit(20, f.m_BodyPortable);
  set_bit(21, f.m_SummarySkipped);
  set_bit(22, f.m_Poisoned);
  set_bit(23, f.m_SealedBuiltin);
  set_bit(24, f.m_Builtin);
  set_bit(25, f.m_DefaultBodyTemplate);
  set_bit(26, f.m_DefaultNeedsRecord);
  set_bit(27, f.m_DefaultNeedsEnum);
  set_bit(28, f.m_HasDefaultBody);
  set_bit(29, f.m_Placeholder);
  set_bit(30, f.m_PartialBody);
  set_bit(31, f.m_ExpressionBody);
  set_bit(32, f.m_Closure);
  set_bit(33, f.m_ClosureScanned);
  set_bit(34, f.m_ClosureRewritten);
  set_bit(35, f.m_ReceiverViewWritten);
  set_bit(36, f.m_Test);
  set_bit(37, f.m_TestSerial);
  set_bit(38, f.m_Bench);
  set_bit(39, f.m_PanicHook);
  set_bit(40, f.m_AsyncFunction);
  set_bit(42, f.m_InferClosureResult);
  w.WriteVarUint(flags);
  w.WriteU8(static_cast<uint8_t>(f.m_CAbi));
  WriteStorePlan(f.m_StoreInto);
  w.WriteVarUint(f.m_TargetFeatures.size());
  for (const auto& s : f.m_TargetFeatures) {
    w.WriteString(s);
  }
  w.WriteVarUint(f.m_InheritedTargetFeatures.size());
  for (const auto& s : f.m_InheritedTargetFeatures) {
    w.WriteString(s);
  }
  WriteGenericParams(f.m_Generics);
  WriteGenericParams(f.m_OwnerBounds);
  w.WriteSpan(f.m_OwnerBoundsSpan);
  w.WriteVarUint(f.m_OwnerGenerics);
  WriteOptType(f.m_MethodType);
  w.WriteBool(f.m_ConformanceStatement.has_value());
  if (f.m_ConformanceStatement) {
    w.WriteVarUint(*f.m_ConformanceStatement);
  }
  w.WriteVarUint(f.m_AlsoImplements.size());
  for (const size_t x : f.m_AlsoImplements) {
    w.WriteVarUint(x);
  }
  WriteOptType(f.m_ReceiverPath);
  WriteOptType(f.m_ConformanceQualifier);
  WriteIfaceRef(f.m_BoundInterface);
  WriteIfaceRef(f.m_DynInterface);
  WriteFnRef(f.m_DefaultTemplate);
  w.WriteBool(f.m_BoundArguments != nullptr);
  if (f.m_BoundArguments) {
    w.WriteVarUint(f.m_BoundArguments->size());
    for (const auto& t : *f.m_BoundArguments) {
      WriteType(t);
    }
  }
  WriteType(f.m_Result);
  w.WriteVarUint(f.m_Parameters.size());
  for (const auto& p : f.m_Parameters) {
    w.WriteString(p.m_Name);
    WriteType(p.m_Type);
    w.WriteSpan(p.m_Span);
    w.WriteBool(p.m_MutableBinding);
    w.LocalSym(p.m_Symbol);
    w.WriteBool(p.m_RawAddress);
    w.WriteBool(p.m_Params);
    w.WriteBool(p.m_Pinning);
  }
  w.WriteVarUint(f.m_ReplacesParameters.size());
  for (const bool bit : f.m_ReplacesParameters) {
    w.WriteBool(bit);
  }
  w.WriteVarUint(f.m_ReplacementSpans.size());
  for (const auto& sp : f.m_ReplacementSpans) {
    w.WriteSpan(sp);
  }
  w.WriteVarUint(f.m_ReplacementCalls.size());
  for (const auto& rc : f.m_ReplacementCalls) {
    w.WriteString(rc.m_Callee);
    w.WriteVarUint(rc.m_CalleeParameter);
    w.WriteVarUint(rc.m_Parameter);
    w.WriteSpan(rc.m_Span);
  }
  WriteOptStmt(f.m_Body.Get());
  w.WriteSpan(f.m_LazyBody);
  WriteTargetPreds(f.m_TargetConditions);
  w.WriteVarUint(f.m_ClosureOuter.size());
  for (const auto& s : f.m_ClosureOuter) {
    w.WriteString(s);
  }
  w.WriteVarUint(f.m_ClosureMoves.size());
  for (const auto& s : f.m_ClosureMoves) {
    w.WriteString(s);
  }
  w.WriteVarUint(f.m_ClosureCaptures.size());
  for (const auto& cap : f.m_ClosureCaptures) {
    w.WriteString(cap.m_Name);
    uint8_t cflags = 0;
    if (cap.m_Assigned) {
      cflags |= (1u << 0);
    }
    if (cap.m_Receiver) {
      cflags |= (1u << 1);
    }
    if (cap.m_Called) {
      cflags |= (1u << 2);
    }
    if (cap.m_ByCopy) {
      cflags |= (1u << 3);
    }
    if (cap.m_WrittenThrough) {
      cflags |= (1u << 4);
    }
    if (cap.m_Moved) {
      cflags |= (1u << 5);
    }
    if (cap.m_Consumed) {
      cflags |= (1u << 6);
    }
    w.WriteU8(cflags);
    w.WriteU8(cap.m_Reborrow);
    w.WriteVarUint(cap.m_Methods.size());
    for (const auto& m : cap.m_Methods) {
      w.WriteString(m);
    }
    w.WriteVarUint(cap.m_Passed.size());
    for (const auto& [cn, ci] : cap.m_Passed) {
      w.WriteString(cn);
      w.WriteVarUint(ci);
    }
  }
  w.WriteVarUint(f.m_PartialMoves.size());
  for (const auto& [sym, path] : f.m_PartialMoves) {
    w.WriteVarInt(sym);
    w.WriteVarUint(path.size());
    for (const size_t x : path) {
      w.WriteVarUint(x);
    }
  }
  w.WriteSpan(f.m_Doc);
  w.WriteString(f.m_TestName);
  w.WriteString(f.m_TestPanics);
  w.WriteVarUint(f.m_TestTags.size());
  for (const auto& s : f.m_TestTags) {
    w.WriteString(s);
  }
  if (f.m_AsyncFunction && !as_poll) {
    // G5.0: the operation type (laid out by the async transform) and its poll.
    WriteStructRef(f.m_AsyncOp);
    WriteFunction(*f.m_AsyncPoll, true);
  }
}

}  // namespace Agni::snapshot_internal
