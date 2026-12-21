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
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/Span.hpp"

namespace Agni::snapshot_internal {

void AstReader::ReadTypeArg(TypeArgument& a) {
  ReadType(a.m_Type, false);
  if (auto e = [&] {
        AstArenaPauseGuard pause;
        return ReadOptExpr();
      }()) {
    a.m_Value = ToSharedExpr(std::move(e));
  }
  a.m_Span = r.ReadSpan();
  a.m_Resolved = r.ReadBool();
}

std::shared_ptr<const TypeArguments> AstReader::ReadTypeArgs() {
  const size_t n = r.Count(kMaxVecItems, 4);
  if (r.failed_) {
    return nullptr;
  }
  auto vec = std::make_shared<TypeArguments>();
  vec->resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadTypeArg((*vec)[i]);
    if (r.failed_) {
      return nullptr;
    }
  }
  return vec;
}

void AstReader::ReadType(Type& t, bool own_traits) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  const uint16_t flags = r.ReadU16();
  if (r.failed_) {
    return;
  }
  const uint8_t form = static_cast<uint8_t>(flags & 0x0Fu);
  if (form > static_cast<uint8_t>(Type::Form::Tuple)) {
    r.Fail();
    return;
  }
  t.m_Form = static_cast<Type::Form>(form);
  t.m_SelfSpelled = (flags & (1u << 4)) != 0;
  t.m_Name = r.ReadTypeName();
  if (flags & (1u << 14)) {
    t.m_ParameterScope = r.ReadString();
  }
  t.m_Length = (flags & (1u << 5)) != 0 ? r.ReadVarUint() : 0;
  if (flags & (1u << 6)) {
    t.m_LengthText = r.ReadString();
  }
  if (flags & (1u << 7)) {
    t.m_Spelling = r.ReadString();
  }
  if (flags & (1u << 8)) {
    AstArenaPauseGuard pause;
    auto ex = std::make_shared<Expr>();
    ReadExpr(*ex);
    t.m_LengthExpr = std::move(ex);
  }
  if (flags & (1u << 9)) {
    auto el = std::make_shared<Type>();
    ReadType(*el, false);
    t.m_Element = std::move(el);
  }
  if (flags & (1u << 10)) {
    auto er = std::make_shared<Type>();
    ReadType(*er, false);
    t.m_Error = std::move(er);
  }
  if (flags & (1u << 11)) {
    const auto packed = r.ReadVarUint();
    if ((packed >> 20) > static_cast<uint64_t>(LiteralRole::WText)) {
      r.Fail();
      return;
    }
    const auto tbits = static_cast<uint32_t>(packed);
    if (own_traits) {
      t.m_Traits = std::make_shared<TypeTraits>(UnpackTraits(tbits));
    } else {
      t.m_Traits = r.InternTraits(tbits);
    }
  }
  if (flags & (1u << 12)) {
    t.m_Args = ReadTypeArgs();
  }
  if (flags & (1u << 13)) {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    auto ps = std::make_shared<std::vector<Type>>();
    ps->resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadType((*ps)[i], false);
      if (r.failed_) {
        return;
      }
    }
    t.m_Params = std::move(ps);
  }
}

void AstReader::ReadOptType(OptionalType& ot) {
  if (r.ReadBool()) {
    Type t;
    ReadType(t, false);
    ot = std::move(t);
  } else {
    ot.Reset();
  }
}

void AstReader::ReadGenericParam(GenericParam& g) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  g.m_Name = r.ReadString();
  g.m_Span = r.ReadSpan();
  const size_t bn = r.Count(kMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  g.m_Bounds.resize(bn);
  for (size_t i = 0; i < bn; ++i) {
    g.m_Bounds[i] = r.ReadString();
  }
  ReadOptType(g.m_ConstType);
  ReadOptType(g.m_DefaultType);
  ReadType(g.m_Type, false);
  const size_t in = r.Count(kMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  if (in > 0) {
    std::vector<SnapIfaceRef> refs(in);
    for (size_t i = 0; i < in; ++i) {
      refs[i] = ReadIfaceRef();
    }
    if (fixups) {
      fixups->generic_param_ifaces.push_back({&g, std::move(refs)});
    } else if (live_by_mod && live_program) {
      g.m_Interfaces.reserve(in);
      for (const auto& ref : refs) {
        const auto resolved = ResolveIface(ref);
        if (!resolved.second) {
          r.Fail();
          return;
        }
        g.m_Interfaces.push_back(resolved);
      }
    }
  }
  const uint16_t flags = r.ReadU16();
  g.m_Linear = (flags & (1u << 0)) != 0;
  g.m_Ref = (flags & (1u << 1)) != 0;
  g.m_CopyBound = (flags & (1u << 2)) != 0;
  g.m_LinearBound = (flags & (1u << 3)) != 0;
  g.m_PlainBound = (flags & (1u << 4)) != 0;
  g.m_ShareBound = (flags & (1u << 5)) != 0;
  g.m_TransferBound = (flags & (1u << 6)) != 0;
  g.m_ReloadSafeBound = (flags & (1u << 7)) != 0;
  g.m_RecordBound = (flags & (1u << 8)) != 0;
  g.m_EnumBound = (flags & (1u << 9)) != 0;
  g.m_FnBoundMutable = (flags & (1u << 10)) != 0;
  g.m_FnBoundOnce = (flags & (1u << 11)) != 0;
  g.m_RequiresResultFree = (flags & (1u << 12)) != 0;
  g.m_RequiresSharedBorrows = (flags & (1u << 13)) != 0;
  g.m_FnBoundLending = (flags & (1u << 15)) != 0;
  if (flags & (1u << 14)) {
    auto unit = ReadUnitRef();
    auto site = std::make_shared<ValueRequirement>();
    site->m_Span = r.ReadSpan();
    const auto kind = r.ReadU8();
    if (kind > std::to_underlying(ValueRequirement::Kind::OwnerPayload)) {
      r.Fail();
      return;
    }
    site->m_Kind = static_cast<ValueRequirement::Kind>(kind);
    if (fixups) {
      fixups->value_requirements.push_back({site, std::move(unit)});
    } else {
      site->m_Unit = ResolveUnit(unit);
      if (!site->m_Unit || site->m_Span.m_Start >= site->m_Span.m_End ||
          site->m_Span.m_End > site->m_Unit->m_Source->m_Text.size()) {
        r.Fail();
        return;
      }
    }
    g.m_RequiresValue = std::move(site);
  }

  const size_t ban = r.Count(kMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  g.m_BoundArgs.resize(ban);
  for (size_t i = 0; i < ban; ++i) {
    if (r.ReadBool()) {
      g.m_BoundArgs[i] = ReadTypeArgs();
      if (r.failed_) {
        return;
      }
    }
  }
  const size_t ian = r.Count(kMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  g.m_InterfaceArgs.resize(ian);
  for (size_t i = 0; i < ian; ++i) {
    const size_t tn = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    g.m_InterfaceArgs[i].resize(tn);
    for (size_t j = 0; j < tn; ++j) {
      ReadType(g.m_InterfaceArgs[i][j], false);
      if (r.failed_) {
        return;
      }
    }
  }
  ReadOptType(g.m_FnBound);
  ReadOptType(g.m_FnSignature);
  const size_t members = r.Count(kMaxVecItems, 2);
  if (r.failed_) {
    return;
  }
  g.m_ResultMembers.resize(members);
  for (auto& member : g.m_ResultMembers) {
    member.m_Name = r.ReadString();
    bool wrapped = false;
    auto target = ReadFnRef(&wrapped);
    if (target.kind != 0) {
      if (!fixups) {
        r.Fail();
        return;
      }
      member.m_Parameter = static_cast<size_t>(r.ReadVarUint());
      if (wrapped) {
        Type wrapper;
        ReadType(wrapper, false);
        member.m_Wrapper = std::move(wrapper);
      }
      fixups->result_members.push_back({&member, std::move(target)});
    }
  }
  const size_t pn = r.Count(kMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  g.m_Projections.resize(pn);
  for (size_t i = 0; i < pn; ++i) {
    ReadGenericParam(g.m_Projections[i]);
    if (r.failed_) {
      return;
    }
  }
}

void AstReader::ReadGenericParams(std::vector<GenericParam>& v) {
  const size_t n = r.Count(kMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  v.resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadGenericParam(v[i]);
    if (r.failed_) {
      return;
    }
  }
}

StorePlan AstReader::ReadStorePlan() {
  if (!r.ReadBool()) {
    return nullptr;
  }
  const size_t n = r.Count(kMaxVecItems, 3);
  if (r.failed_) {
    return nullptr;
  }
  auto vec = std::make_shared<std::vector<StoreInto>>();
  vec->resize(n);
  for (size_t i = 0; i < n; ++i) {
    auto& si = (*vec)[i];
    si.m_Dest = static_cast<size_t>(r.ReadVarUint());
    const uint8_t flags = r.ReadU8();
    si.m_Exact = (flags & 1u) != 0;
    si.m_Whole = (flags & 2u) != 0;
    si.m_Opaque = (flags & 4u) != 0;
    const size_t sn = r.Count(kMaxVecItems, 2);
    if (r.failed_) {
      return nullptr;
    }
    si.m_Sources.resize(sn);
    for (size_t j = 0; j < sn; ++j) {
      si.m_Sources[j].m_Index = static_cast<size_t>(r.ReadVarUint());
      const uint8_t sk = r.ReadU8();
      if (sk > static_cast<uint8_t>(StoreInto::Kind::Other)) {
        r.Fail();
        return nullptr;
      }
      si.m_Sources[j].m_Kind = static_cast<StoreInto::Kind>(sk);
    }
  }
  return vec;
}

std::pair<SnapFnRef, std::vector<Type>> AstReader::ReadInstanceCallRaw() {
  std::pair<SnapFnRef, std::vector<Type>> out;
  out.first = ReadFnRef();
  const size_t n = r.Count(kMaxVecItems, 3);
  if (r.failed_) {
    return out;
  }
  out.second.resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadType(out.second[i], false);
    if (r.failed_) {
      return out;
    }
  }
  return out;
}

}  // namespace Agni::snapshot_internal
