#include "cache/snapshot/model_reader.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cache/snapshot/ModelReaderInternal.hpp"
#include "cache/snapshot/binary.h"
#include "cache/snapshot/format.h"
#include "cache/snapshot/references.h"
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
  ReadType(a.type, false);
  if (auto e = [&] {
        AstArenaPauseGuard pause;
        return ReadOptExpr();
      }()) {
    a.value = to_shared_expr(std::move(e));
  }
  a.span = r.ReadSpan();
  a.resolved = r.ReadBool();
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
  if (form > static_cast<uint8_t>(Type::Tuple)) {
    r.Fail();
    return;
  }
  t.form = static_cast<Type::Form>(form);
  t.self_spelled = (flags & (1u << 4)) != 0;
  t.name = r.ReadTypeName();
  if (flags & (1u << 14)) {
    t.parameter_scope = r.ReadString();
  }
  t.length = (flags & (1u << 5)) != 0 ? r.ReadVarUint() : 0;
  if (flags & (1u << 6)) {
    t.length_text = r.ReadString();
  }
  if (flags & (1u << 7)) {
    t.spelling = r.ReadString();
  }
  if (flags & (1u << 8)) {
    AstArenaPauseGuard pause;
    auto ex = std::make_shared<Expr>();
    ReadExpr(*ex);
    t.length_expr = std::move(ex);
  }
  if (flags & (1u << 9)) {
    auto el = std::make_shared<Type>();
    ReadType(*el, false);
    t.element = std::move(el);
  }
  if (flags & (1u << 10)) {
    auto er = std::make_shared<Type>();
    ReadType(*er, false);
    t.error = std::move(er);
  }
  if (flags & (1u << 11)) {
    const auto packed = r.ReadVarUint();
    if ((packed >> 20) > static_cast<uint64_t>(LiteralRole::WText)) {
      r.Fail();
      return;
    }
    const auto tbits = static_cast<uint32_t>(packed);
    if (own_traits) {
      t.traits = std::make_shared<TypeTraits>(UnpackTraits(tbits));
    } else {
      t.traits = r.InternTraits(tbits);
    }
  }
  if (flags & (1u << 12)) {
    t.args = ReadTypeArgs();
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
    t.params = std::move(ps);
  }
}

void AstReader::ReadOptType(OptionalType& ot) {
  if (r.ReadBool()) {
    Type t;
    ReadType(t, false);
    ot = std::move(t);
  } else {
    ot.reset();
  }
}

void AstReader::ReadGenericParam(GenericParam& g) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  g.name = r.ReadString();
  g.span = r.ReadSpan();
  const size_t bn = r.Count(kMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  g.bounds.resize(bn);
  for (size_t i = 0; i < bn; ++i) {
    g.bounds[i] = r.ReadString();
  }
  ReadOptType(g.const_type);
  ReadOptType(g.default_type);
  ReadType(g.type, false);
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
      g.interfaces.reserve(in);
      for (const auto& ref : refs) {
        const auto resolved = ResolveIface(ref);
        if (!resolved.second) {
          r.Fail();
          return;
        }
        g.interfaces.push_back(resolved);
      }
    }
  }
  const uint16_t flags = r.ReadU16();
  g.linear = (flags & (1u << 0)) != 0;
  g.ref = (flags & (1u << 1)) != 0;
  g.copy_bound = (flags & (1u << 2)) != 0;
  g.linear_bound = (flags & (1u << 3)) != 0;
  g.plain_bound = (flags & (1u << 4)) != 0;
  g.share_bound = (flags & (1u << 5)) != 0;
  g.transfer_bound = (flags & (1u << 6)) != 0;
  g.reload_safe_bound = (flags & (1u << 7)) != 0;
  g.record_bound = (flags & (1u << 8)) != 0;
  g.enum_bound = (flags & (1u << 9)) != 0;
  g.fn_bound_mutable = (flags & (1u << 10)) != 0;
  g.fn_bound_once = (flags & (1u << 11)) != 0;
  g.requires_result_free = (flags & (1u << 12)) != 0;
  g.requires_shared_borrows = (flags & (1u << 13)) != 0;
  g.fn_bound_lending = (flags & (1u << 15)) != 0;
  if (flags & (1u << 14)) {
    auto unit = ReadUnitRef();
    auto site = std::make_shared<ValueRequirement>();
    site->span = r.ReadSpan();
    const auto kind = r.ReadU8();
    if (kind > ValueRequirement::OwnerPayload) {
      r.Fail();
      return;
    }
    site->kind = static_cast<ValueRequirement::Kind>(kind);
    if (fixups) {
      fixups->value_requirements.push_back({site, std::move(unit)});
    } else {
      site->unit = ResolveUnit(unit);
      if (!site->unit || site->span.m_Start >= site->span.m_End ||
          site->span.m_End > site->unit->source->m_Text.size()) {
        r.Fail();
        return;
      }
    }
    g.requires_value = std::move(site);
  }

  const size_t ban = r.Count(kMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  g.bound_args.resize(ban);
  for (size_t i = 0; i < ban; ++i) {
    if (r.ReadBool()) {
      g.bound_args[i] = ReadTypeArgs();
      if (r.failed_) {
        return;
      }
    }
  }
  const size_t ian = r.Count(kMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  g.interface_args.resize(ian);
  for (size_t i = 0; i < ian; ++i) {
    const size_t tn = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    g.interface_args[i].resize(tn);
    for (size_t j = 0; j < tn; ++j) {
      ReadType(g.interface_args[i][j], false);
      if (r.failed_) {
        return;
      }
    }
  }
  ReadOptType(g.fn_bound);
  ReadOptType(g.fn_signature);
  const size_t members = r.Count(kMaxVecItems, 2);
  if (r.failed_) {
    return;
  }
  g.result_members.resize(members);
  for (auto& member : g.result_members) {
    member.name = r.ReadString();
    bool wrapped = false;
    auto target = ReadFnRef(&wrapped);
    if (target.kind != 0) {
      if (!fixups) {
        r.Fail();
        return;
      }
      member.parameter = static_cast<size_t>(r.ReadVarUint());
      if (wrapped) {
        Type wrapper;
        ReadType(wrapper, false);
        member.wrapper = std::move(wrapper);
      }
      fixups->result_members.push_back({&member, std::move(target)});
    }
  }
  const size_t pn = r.Count(kMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  g.projections.resize(pn);
  for (size_t i = 0; i < pn; ++i) {
    ReadGenericParam(g.projections[i]);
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
    si.dest = static_cast<size_t>(r.ReadVarUint());
    const uint8_t flags = r.ReadU8();
    si.exact = (flags & 1u) != 0;
    si.whole = (flags & 2u) != 0;
    si.opaque = (flags & 4u) != 0;
    const size_t sn = r.Count(kMaxVecItems, 2);
    if (r.failed_) {
      return nullptr;
    }
    si.sources.resize(sn);
    for (size_t j = 0; j < sn; ++j) {
      si.sources[j].index = static_cast<size_t>(r.ReadVarUint());
      const uint8_t sk = r.ReadU8();
      if (sk > static_cast<uint8_t>(StoreInto::Other)) {
        r.Fail();
        return nullptr;
      }
      si.sources[j].kind = static_cast<StoreInto::Kind>(sk);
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
