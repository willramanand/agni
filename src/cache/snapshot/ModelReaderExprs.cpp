#include "cache/snapshot/ModelReader.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cache/snapshot/ModelReaderInternal.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/References.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/GenericParam.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni::snapshot_internal {

E AstReader::ReadOptExpr() {
  if (!r.ReadBool()) {
    return nullptr;
  }
  auto e = MakeExpr();
  ReadExpr(*e);
  if (r.failed_) {
    return nullptr;
  }
  return e;
}

void AstReader::ReadMatchValuePattern(MatchValuePattern& vp) {
  vp.m_Low = ReadOptExpr();
  vp.m_High = ReadOptExpr();
  vp.m_Span = r.ReadSpan();
  vp.m_Exclusive = r.ReadBool();
}

std::shared_ptr<MatchPattern> AstReader::ReadMatchPattern() {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return nullptr;
  }
  AstArenaPauseGuard pause;
  auto mp = std::make_shared<MatchPattern>();
  const uint8_t k = r.ReadU8();
  if (k > static_cast<uint8_t>(MatchPattern::Kind::Variant)) {
    r.Fail();
    return nullptr;
  }
  mp->m_Kind = static_cast<MatchPattern::Kind>(k);
  mp->m_Span = r.ReadSpan();
  mp->m_Name = r.ReadString();
  ReadOptType(mp->m_StructType);
  const size_t en = r.Count(kMaxVecItems, 3);
  if (r.failed_) {
    return nullptr;
  }
  mp->m_Entries.resize(en);
  for (size_t i = 0; i < en; ++i) {
    mp->m_Entries[i].m_Key = r.ReadString();
    mp->m_Entries[i].m_Span = r.ReadSpan();
    if (r.ReadBool()) {
      mp->m_Entries[i].m_Sub = ReadMatchPattern();
      if (r.failed_) {
        return nullptr;
      }
    }
  }
  const size_t vn = r.Count(kMaxVecItems, 3);
  if (r.failed_) {
    return nullptr;
  }
  mp->m_Values.resize(vn);
  for (size_t i = 0; i < vn; ++i) {
    ReadMatchValuePattern(mp->m_Values[i]);
    if (r.failed_) {
      return nullptr;
    }
  }
  mp->m_BoolVal = r.ReadBool();
  mp->m_Arity = static_cast<size_t>(r.ReadVarUint());
  mp->m_Rest = r.ReadBool();
  return mp;
}

void AstReader::ReadMatchArm(MatchArm& arm) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  arm.m_Span = r.ReadSpan();
  arm.m_Variant = r.ReadString();
  auto read_strs = [&](std::vector<std::string>& v) {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    v.resize(n);
    for (size_t i = 0; i < n; ++i) {
      v[i] = r.ReadString();
    }
  };
  read_strs(arm.m_Fields);
  read_strs(arm.m_Bindings);
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    arm.m_FieldIndices.resize(n);
    for (size_t i = 0; i < n; ++i) {
      arm.m_FieldIndices[i] = static_cast<size_t>(r.ReadVarUint());
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    arm.m_Symbols.resize(n);
    for (size_t i = 0; i < n; ++i) {
      arm.m_Symbols[i] = static_cast<int>(r.ReadVarInt());
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    arm.m_Types.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadType(arm.m_Types[i], false);
    }
  }
  arm.m_VariantIndex = static_cast<size_t>(r.ReadVarUint());
  const uint8_t flags = r.ReadU8();
  arm.m_Wildcard = (flags & (1u << 0)) != 0;
  arm.m_Terminates = (flags & (1u << 1)) != 0;
  arm.m_Positional = (flags & (1u << 2)) != 0;
  arm.m_IsStructPattern = (flags & (1u << 3)) != 0;
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    arm.m_Values.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadMatchValuePattern(arm.m_Values[i]);
    }
  }
  if (r.ReadBool()) {
    arm.m_Pattern = ReadMatchPattern();
    if (r.failed_) {
      return;
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    arm.m_PayloadPatterns.resize(n);
    for (size_t i = 0; i < n; ++i) {
      if (r.ReadBool()) {
        arm.m_PayloadPatterns[i] = ReadMatchPattern();
        if (r.failed_) {
          return;
        }
      }
    }
  }
  arm.m_OrGroup = static_cast<uint32_t>(r.ReadVarUint());
  {
    const size_t altn = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    arm.m_Alternatives.resize(altn);
    for (size_t i = 0; i < altn; ++i) {
      auto& alt = arm.m_Alternatives[i];
      alt.m_Span = r.ReadSpan();
      alt.m_Variant = r.ReadString();
      read_strs(alt.m_Fields);
      read_strs(alt.m_Bindings);
      const size_t apn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      alt.m_PayloadPatterns.resize(apn);
      for (size_t j = 0; j < apn; ++j) {
        if (r.ReadBool()) {
          alt.m_PayloadPatterns[j] = ReadMatchPattern();
          if (r.failed_) {
            return;
          }
        }
      }
      alt.m_Positional = r.ReadBool();
      if (r.failed_) {
        return;
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    arm.m_FieldPaths.resize(n);
    for (size_t i = 0; i < n; ++i) {
      const size_t pn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      arm.m_FieldPaths[i].resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        arm.m_FieldPaths[i][j] = static_cast<size_t>(r.ReadVarUint());
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    arm.m_FieldTests.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& ft = arm.m_FieldTests[i];
      const size_t pn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      ft.m_Path.resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        ft.m_Path[j] = static_cast<size_t>(r.ReadVarUint());
      }
      const size_t rn = r.Count(kMaxVecItems, 2);
      if (r.failed_) {
        return;
      }
      ft.m_Ranges.resize(rn);
      for (size_t j = 0; j < rn; ++j) {
        ft.m_Ranges[j].m_Low = r.ReadWide();
        ft.m_Ranges[j].m_High = r.ReadWide();
      }
      ReadType(ft.m_Type, false);
      ft.m_IsBool = r.ReadBool();
      ft.m_BoolVal = r.ReadBool();
      ft.m_Span = r.ReadSpan();
      ft.m_IsTag = r.ReadBool();
      ft.m_Tag = static_cast<size_t>(r.ReadVarUint());
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    arm.m_DropPaths.resize(n);
    for (size_t i = 0; i < n; ++i) {
      const size_t pn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      arm.m_DropPaths[i].first.resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        arm.m_DropPaths[i].first[j] = static_cast<size_t>(r.ReadVarUint());
      }
      ReadType(arm.m_DropPaths[i].second, false);
    }
  }
  arm.m_Guard = ReadOptExpr();
  arm.m_Expr = ReadOptExpr();
  arm.m_Body = ReadOptStmt();
  ReadTargetPreds(arm.m_TargetConditions);
}

void AstReader::ReadExpr(Expr& e) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  const uint8_t k = r.ReadU8();
  const uint8_t lit = r.ReadU8();
  if (r.failed_ || k > static_cast<uint8_t>(Expr::Kind::PointerMethod) ||
      lit > static_cast<uint8_t>(Expr::Literal::DirEntries)) {
    r.Fail();
    return;
  }
  e.m_Kind = static_cast<Expr::Kind>(k);
  e.m_Literal = static_cast<Expr::Literal>(lit);
  e.m_Span = r.ReadSpan();
  e.m_Text = r.ReadString();
  const uint32_t flags = static_cast<uint32_t>(r.ReadVarUint());
  const uint16_t ext = r.ReadU16();
  if (r.failed_) {
    return;
  }
  e.m_Parenthesized = (flags & (1u << 0)) != 0;
  e.m_RawValueRead = (flags & (1u << 1)) != 0;
  e.m_RangeIndex = (flags & (1u << 2)) != 0;
  e.m_RestDefaults = (flags & (1u << 3)) != 0;
  e.m_TypeArgsOnType = (flags & (1u << 4)) != 0;
  e.m_SelfSpelled = (flags & (1u << 5)) != 0;
  e.m_ParamsPack = (flags & (1u << 6)) != 0;
  e.m_BorrowCarried = (flags & (1u << 7)) != 0;
  e.m_IsPlace = (flags & (1u << 8)) != 0;
  e.m_MutablePlace = (flags & (1u << 9)) != 0;
  e.m_RedundantCast = (flags & (1u << 11)) != 0;
  e.m_UnionMember = (flags & (1u << 12)) != 0;
  e.m_Terminates = (flags & (1u << 13)) != 0;
  e.m_StatementMatch = (flags & (1u << 14)) != 0;
  e.m_OperandsFirst = (flags & (1u << 15)) != 0;
  e.m_FreshLoan = (flags & (1u << 16)) != 0;
  e.m_CarriedView = (flags & (1u << 17)) != 0;
  e.m_StoreResult = (flags & (1u << 18)) != 0;
  e.m_ScopedSpawn = (flags & (1u << 19)) != 0;
  e.m_Interpolation = (flags & (1u << 20)) != 0;
  e.m_Prechecked = (flags & (1u << 21)) != 0;
  e.m_ResultConstructor = (flags & (1u << 22)) != 0;
  e.m_LayoutQuery = (flags & (1u << 23)) != 0;
  e.m_EmbedPending = (flags & (1u << 24)) != 0;
  e.m_MovesOpaqueInputs = (flags & (1u << 25)) != 0;
  e.m_Autoref = (flags & (1u << 26)) != 0;

  ReadType(e.m_Type, false);
  if (ext & (1u << 0)) {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.m_Args.resize(n);
    for (size_t i = 0; i < n; ++i) {
      e.m_Args[i] = ReadOptExpr();
      if (r.failed_) {
        return;
      }
    }
  }
  if (ext & (1u << 1)) {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.m_Arms.resize(n);
    for (size_t i = 0; i < n; ++i) {
      if (r.ReadBool()) {
        e.m_Arms[i] = MakeMatchArm();
        ReadMatchArm(*e.m_Arms[i]);
        if (r.failed_) {
          return;
        }
      }
    }
  }
  if (ext & (1u << 2)) {
    AstArenaPauseGuard pause;
    auto c = std::make_shared<Expr>();
    ReadExpr(*c);
    e.m_Count = std::move(c);
  }
  if (ext & (1u << 3)) {
    Type ct;
    ReadType(ct, false);
    e.m_CastType = std::move(ct);
  }
  if (ext & (1u << 4)) {
    e.m_Constant = r.ReadWide();
  }
  if (ext & (1u << 5)) {
    e.m_FloatingConstant = r.ReadF64();
  }
  if (ext & (1u << 6)) {
    e.m_Symbol = static_cast<int>(r.ReadVarInt());
    e.m_DynSlot = static_cast<int>(r.ReadVarInt());
    e.m_Wrap = static_cast<int>(r.ReadVarInt());
  }
  if (ext & (1u << 7)) {
    e.m_LinkName = r.ReadString();
  }
  if (ext & (1u << 8)) {
    e.m_TypeArgs = ReadTypeArgs();
  }

  StdSnapshotUnitFixups::ExprPtrFixup efix;
  efix.expr = &e;
  bool need_efix = false;
  if (ext & (1u << 9)) {
    auto ic = ReadInstanceCallRaw();
    if (fixups) {
      efix.instance_call = std::move(ic);
      need_efix = true;
    } else if (live_by_mod && live_program) {
      auto made = std::make_shared<InstanceCall>();
      made->m_Generic = ResolveFn(ic.first);
      if (!made->m_Generic) {
        r.Fail();
        return;
      }
      made->m_Args = std::move(ic.second);
      e.m_InstanceCall = std::move(made);
    }
  }
  if (ext & (1u << 10)) {
    auto bi = ReadIfaceRef();
    auto di = ReadIfaceRef();
    if (!bi.module_name.empty()) {
      if (fixups) {
        efix.bound_iface = std::move(bi);
        need_efix = true;
      } else {
        e.m_BoundInterface = ResolveIface(bi).second;
        if (!e.m_BoundInterface) {
          r.Fail();
          return;
        }
      }
    }
    if (!di.module_name.empty()) {
      if (fixups) {
        efix.dyn_iface = std::move(di);
        need_efix = true;
      } else {
        e.m_DynInterface = ResolveIface(di).second;
        if (!e.m_DynInterface) {
          r.Fail();
          return;
        }
      }
    }
    if (r.ReadBool()) {
      const size_t n = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      if (fixups) {
        efix.has_dyn_slot_calls = true;
        efix.dyn_slot_calls.resize(n);
        for (size_t i = 0; i < n; ++i) {
          if (r.ReadBool()) {
            efix.dyn_slot_calls[i] = ReadInstanceCallRaw();
          }
        }
        need_efix = true;
      } else {
        auto vec = std::make_shared<
            std::vector<std::shared_ptr<const InstanceCall>>>();
        vec->resize(n);
        for (size_t i = 0; i < n; ++i) {
          if (r.ReadBool()) {
            auto ic = ReadInstanceCallRaw();
            auto made = std::make_shared<InstanceCall>();
            made->m_Generic = ResolveFn(ic.first);
            if (!made->m_Generic) {
              r.Fail();
              return;
            }
            made->m_Args = std::move(ic.second);
            (*vec)[i] = std::move(made);
          }
        }
        e.m_DynSlotCalls = std::move(vec);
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
      e.m_BoundArguments = std::move(ba);
    }
  }
  if (need_efix && fixups) {
    fixups->expr_ptrs.push_back(std::move(efix));
  }
  if (ext & (1u << 11)) {
    if (r.ReadBool()) {
      e.m_BorrowSource = static_cast<size_t>(r.ReadVarUint());
    }
    const size_t bfn = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.m_BorrowField.resize(bfn);
    for (size_t i = 0; i < bfn; ++i) {
      e.m_BorrowField[i] = static_cast<size_t>(r.ReadVarUint());
    }
    if (r.ReadBool()) {
      const size_t bmn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      auto bm = std::make_shared<std::vector<size_t>>();
      bm->resize(bmn);
      for (size_t i = 0; i < bmn; ++i) {
        (*bm)[i] = static_cast<size_t>(r.ReadVarUint());
      }
      e.m_BorrowSourcesMore = std::move(bm);
    }
    e.m_StoreInto = ReadStorePlan();
  }
  if (ext & (1u << 12)) {
    e.m_PackedAlign = r.ReadVarUint();
    e.m_BitWidth = r.ReadVarUint();
    e.m_TreeDepth = static_cast<size_t>(r.ReadVarUint());
    e.m_ModuleSegments = static_cast<size_t>(r.ReadVarUint());
  }
  if (ext & (1u << 13)) {
    const size_t fnn = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.m_FieldNames.resize(fnn);
    for (size_t i = 0; i < fnn; ++i) {
      e.m_FieldNames[i] = r.ReadString();
    }
    const size_t fin = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.m_FieldIndices.resize(fin);
    for (size_t i = 0; i < fin; ++i) {
      e.m_FieldIndices[i] = static_cast<size_t>(r.ReadVarUint());
    }
  }
}

S AstReader::ReadOptStmt() {
  if (!r.ReadBool()) {
    return nullptr;
  }
  auto s = MakeStmt();
  ReadStmt(*s);
  if (r.failed_) {
    return nullptr;
  }
  return s;
}

void AstReader::ReadStmt(Stmt& s) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  const uint8_t k = r.ReadU8();
  if (r.failed_ || k > static_cast<uint8_t>(Stmt::Kind::ConstFor)) {
    r.Fail();
    return;
  }
  s.m_Kind = static_cast<Stmt::Kind>(k);
  const uint16_t flags = r.ReadU16();
  if (r.failed_) {
    return;
  }
  s.m_MutableBinding = (flags & (1u << 0)) != 0;
  s.m_ValueFirst = (flags & (1u << 1)) != 0;
  s.m_UnsafeBlock = (flags & (1u << 2)) != 0;
  s.m_IfLetPattern = (flags & (1u << 3)) != 0;
  s.m_RangeFor = (flags & (1u << 4)) != 0;
  s.m_ForIn = (flags & (1u << 5)) != 0;
  s.m_ForExclusive = (flags & (1u << 6)) != 0;
  s.m_ForEnumerate = (flags & (1u << 7)) != 0;
  s.m_DestructurePart = (flags & (1u << 8)) != 0;
  s.m_DestructureEnd = (flags & (1u << 9)) != 0;
  s.m_Span = r.ReadSpan();
  s.m_Symbol = static_cast<int>(r.ReadVarInt());
  s.m_LoopDepth = static_cast<int>(r.ReadVarInt());
  s.m_Name = r.ReadString();
  if (flags & (1u << 13)) {
    s.m_Op = r.ReadString();
    s.m_Label = r.ReadString();
  }
  if (flags & (1u << 10)) {
    auto d = std::make_shared<Stmt::Destructure>();
    ReadType(d->m_Type, false);
    const size_t fn = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    d->m_Fields.resize(fn);
    for (size_t i = 0; i < fn; ++i) {
      d->m_Fields[i] = r.ReadString();
    }
    const size_t nn = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    d->m_Names.resize(nn);
    for (size_t i = 0; i < nn; ++i) {
      d->m_Names[i] = r.ReadString();
    }
    const size_t sn = r.Count(kMaxVecItems, 2);
    if (r.failed_) {
      return;
    }
    d->m_Spans.resize(sn);
    for (size_t i = 0; i < sn; ++i) {
      d->m_Spans[i] = r.ReadSpan();
    }
    const size_t in = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    d->m_Indices.resize(in);
    for (size_t i = 0; i < in; ++i) {
      d->m_Indices[i] = static_cast<size_t>(r.ReadVarUint());
    }
    d->m_Arity = static_cast<size_t>(r.ReadVarUint());
    d->m_Rest = r.ReadBool();
    d->m_Tuple = r.ReadBool();
    d->m_AllowRef = r.ReadBool();
    s.m_Destructure = std::move(d);
  }
  if (flags & (1u << 11)) {
    auto cf = std::make_shared<Stmt::ConstForInfo>();
    const uint8_t ck = r.ReadU8();
    if (ck > static_cast<uint8_t>(Stmt::ConstForInfo::Kind::MethodSig)) {
      r.Fail();
      return;
    }
    cf->m_Kind = static_cast<Stmt::ConstForInfo::Kind>(ck);
    cf->m_VarName = r.ReadString();
    cf->m_VarSpan = r.ReadSpan();
    cf->m_ParamName = r.ReadString();
    ReadGenericParams(cf->m_Bounds);
    const size_t pn = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    cf->m_PrefixTypes.resize(pn);
    for (size_t i = 0; i < pn; ++i) {
      ReadType(cf->m_PrefixTypes[i], false);
    }
    ReadType(cf->m_TargetType, false);
    ReadType(cf->m_FieldType, false);
    cf->m_ParentVariantSymbol = static_cast<int>(r.ReadVarInt());
    s.m_ConstFor = std::move(cf);
  }
  if (flags & (1u << 12)) {
    Type at;
    ReadType(at, false);
    s.m_Annotation = std::move(at);
  }
  ReadType(s.m_Type, false);
  s.m_Expr = ReadOptExpr();
  s.m_Condition = ReadOptExpr();
  s.m_Place = ReadOptExpr();
  const size_t stn = r.Count(kMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  s.m_Statements.resize(stn);
  for (size_t i = 0; i < stn; ++i) {
    s.m_Statements[i] = ReadOptStmt();
    if (r.failed_) {
      return;
    }
  }
  s.m_Body = ReadOptStmt();
  s.m_Otherwise = ReadOptStmt();
  s.m_Init = ReadOptStmt();
  s.m_Increment = ReadOptStmt();
}

}  // namespace Agni::snapshot_internal
