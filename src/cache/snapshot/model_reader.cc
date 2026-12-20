#include "cache/snapshot/model_reader.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/string_hash.h"
#include "cache/snapshot/binary.h"
#include "cache/snapshot/format.h"
#include "cache/snapshot/references.h"
#include "language/capabilities.h"
#include "language/lang_items.h"
#include "model/annotation.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/program.h"
#include "model/store_plan.h"
#include "model/traits.h"
#include "model/type.h"
#include "model/unit.h"
#include "source/span.h"
#include "target.hpp"

namespace crux::snapshot_internal {

namespace {
bool NamedAs(const Type& type, std::string_view name) {
  return type.form == Type::Named && type.name == name;
}

struct DepthGuard {
  BinReader& r;
  bool ok;
  explicit DepthGuard(BinReader& reader) : r(reader), ok(reader.EnterDepth()) {}
  ~DepthGuard() {
    if (ok) {
      r.LeaveDepth();
    }
  }
  DepthGuard(const DepthGuard&) = delete;
  DepthGuard& operator=(const DepthGuard&) = delete;
};

}  // namespace

// A live unit's function named by `ref` (kind 1 / 2 / 3), else null. Kind 3 =
// the poll of `module.functions[fn_idx]` (G5.0), attached by hydration before
// any ref resolves.
Function* ResolveUnitFn(Unit& u, const SnapFnRef& ref) {
  if (ref.kind == 1) {
    return ref.fn_idx < u.module.functions.size()
               ? &u.module.functions[ref.fn_idx]
               : nullptr;
  }
  if (ref.kind == 2) {
    return ref.fn_idx < u.module.synthesized_methods.size()
               ? u.module.synthesized_methods[ref.fn_idx].get()
               : nullptr;
  }
  if (ref.kind == 3) {
    return ref.fn_idx < u.module.functions.size()
               ? u.module.functions[ref.fn_idx].async_poll
               : nullptr;
  }
  return nullptr;
}

SnapUnitRef AstReader::ReadUnitRef() { return SnapUnitRef{r.ReadString()}; }

SnapIfaceRef AstReader::ReadIfaceRef() {
  const uint8_t present = r.ReadU8();
  if (r.failed_ || present == 0) {
    return {};
  }
  if (present != 1) {
    r.Fail();
    return {};
  }
  SnapIfaceRef ref;
  ref.module_name = r.ReadString();
  ref.iface_idx = static_cast<uint32_t>(r.ReadVarUint());
  return ref;
}

SnapFnRef AstReader::ReadFnRef(bool* wrapped) {
  auto kind = r.ReadU8();
  if (kind == 4 && wrapped) {
    *wrapped = true;
    kind = r.ReadU8();
    if (kind == 0) {
      r.Fail();
    }
  }
  if (r.failed_ || kind == 0) {
    return {};
  }
  if (kind != 1 && kind != 2 && kind != 3) {
    r.Fail();
    return {};
  }
  SnapFnRef ref;
  ref.kind = kind;
  ref.module_name = r.ReadString();
  ref.fn_idx = static_cast<uint32_t>(r.ReadVarUint());
  return ref;
}

SnapStructRef AstReader::ReadStructRef() {
  const uint8_t present = r.ReadU8();
  if (r.failed_ || present == 0) {
    return {};
  }
  if (present != 1 && present != 2) {
    r.Fail();
    return {};
  }
  SnapStructRef ref;
  ref.module_name = r.ReadString();
  if (present == 2) {
    ref.env_name = r.ReadString();
    if (!r.failed_ && (ref.module_name.empty() || ref.env_name.empty())) {
      r.Fail();
    }
    return ref;
  }
  ref.struct_idx = static_cast<uint32_t>(r.ReadVarUint());
  return ref;
}

SnapEnumRef AstReader::ReadEnumRef() {
  const uint8_t present = r.ReadU8();
  if (r.failed_ || present == 0) {
    return {};
  }
  if (present != 1) {
    r.Fail();
    return {};
  }
  SnapEnumRef ref;
  ref.module_name = r.ReadString();
  ref.enum_idx = static_cast<uint32_t>(r.ReadVarUint());
  return ref;
}

SnapConstRef AstReader::ReadConstRef() {
  const uint8_t present = r.ReadU8();
  if (r.failed_ || present == 0) {
    return {};
  }
  if (present != 1) {
    r.Fail();
    return {};
  }
  SnapConstRef ref;
  ref.module_name = r.ReadString();
  ref.const_idx = static_cast<uint32_t>(r.ReadVarUint());
  return ref;
}

Unit* AstReader::ResolveUnit(const SnapUnitRef& ref) const {
  if (ref.module_name.empty() || !live_by_mod || !live_program) {
    return nullptr;
  }
  const auto it = live_by_mod->find(ref.module_name);
  if (it == live_by_mod->end()) {
    return nullptr;
  }
  return live_program->units[it->second].get();
}

std::pair<Unit*, const Interface*> AstReader::ResolveIface(
    const SnapIfaceRef& ref) const {
  if (ref.module_name.empty() || !live_by_mod || !live_program) {
    return {nullptr, nullptr};
  }
  const auto it = live_by_mod->find(ref.module_name);
  if (it == live_by_mod->end()) {
    return {nullptr, nullptr};
  }
  Unit* u = live_program->units[it->second].get();
  if (ref.iface_idx >= u->module.interfaces.size()) {
    return {nullptr, nullptr};
  }
  return {u, &u->module.interfaces[ref.iface_idx]};
}

Function* AstReader::ResolveFn(const SnapFnRef& ref) const {
  if (ref.kind == 0 || ref.module_name.empty() || !live_by_mod ||
      !live_program) {
    return nullptr;
  }
  const auto it = live_by_mod->find(ref.module_name);
  if (it == live_by_mod->end()) {
    return nullptr;
  }
  Unit* u = live_program->units[it->second].get();
  return ResolveUnitFn(*u, ref);
}

const Structure* AstReader::ResolveStruct(const SnapStructRef& ref) const {
  if (ref.module_name.empty() || !live_by_mod || !live_program) {
    return nullptr;
  }
  const auto it = live_by_mod->find(ref.module_name);
  if (it == live_by_mod->end()) {
    return nullptr;
  }
  if (!ref.env_name.empty()) {
    // A closure env template hydrated from `closure_environments` (decoded
    // first): only a non-instance env of the named module resolves.
    const auto found = live_program->structures->find(ref.env_name);
    if (found == live_program->structures->end()) {
      return nullptr;
    }
    const Structure* env = found->second;
    return env && (env->closure || env->async_fn) && !env->instance_of &&
                   env->module_name == ref.module_name
               ? env
               : nullptr;
  }
  const Unit& u = *live_program->units[it->second];
  return ref.struct_idx < u.module.structures.size()
             ? &u.module.structures[ref.struct_idx]
             : nullptr;
}

const Enumeration* AstReader::ResolveEnum(const SnapEnumRef& ref) const {
  if (ref.module_name.empty() || !live_by_mod || !live_program) {
    return nullptr;
  }
  const auto it = live_by_mod->find(ref.module_name);
  if (it == live_by_mod->end()) {
    return nullptr;
  }
  const Unit& u = *live_program->units[it->second];
  return ref.enum_idx < u.module.enumerations.size()
             ? &u.module.enumerations[ref.enum_idx]
             : nullptr;
}

const Constant* AstReader::ResolveConst(const SnapConstRef& ref) const {
  if (ref.module_name.empty() || !live_by_mod || !live_program) {
    return nullptr;
  }
  const auto it = live_by_mod->find(ref.module_name);
  if (it == live_by_mod->end()) {
    return nullptr;
  }
  const Unit& u = *live_program->units[it->second];
  return ref.const_idx < u.module.constants.size()
             ? &u.module.constants[ref.const_idx]
             : nullptr;
}

void AstReader::ReadTargetPred(TargetPredicate& p) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  const uint8_t k = r.ReadU8();
  if (k > static_cast<uint8_t>(TargetPredicate::Not)) {
    r.Fail();
    return;
  }
  p.kind = static_cast<TargetPredicate::Kind>(k);
  p.predicate = r.ReadString();
  p.value = r.ReadString();
  p.span = r.ReadSpan();
  const size_t n = r.Count(kMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  p.children.resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadTargetPred(p.children[i]);
    if (r.failed_) {
      return;
    }
  }
}

void AstReader::ReadTargetPreds(std::vector<TargetPredicate>& v) {
  const size_t n = r.Count(kMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  v.resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadTargetPred(v[i]);
    if (r.failed_) {
      return;
    }
  }
}

void AstReader::ReadBuiltinAnn(BuiltinAnnotation& a) {
  a.space = r.ReadString();
  a.name = r.ReadString();
  if (r.ReadBool()) {
    a.number = static_cast<unsigned long long>(r.ReadVarUint());
  }
  if (r.ReadBool()) {
    a.text = r.ReadString();
  }
  a.span = r.ReadSpan();
  const size_t n = r.Count(kMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  a.more_texts.resize(n);
  for (size_t i = 0; i < n; ++i) {
    a.more_texts[i] = r.ReadString();
  }
  if (r.ReadBool()) {
    a.constant = r.ReadString();
  }
  a.constant_span = r.ReadSpan();
}

void AstReader::ReadBuiltinAnns(std::vector<BuiltinAnnotation>& v) {
  const size_t n = r.Count(kMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  v.resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadBuiltinAnn(v[i]);
    if (r.failed_) {
      return;
    }
  }
}

void AstReader::ReadUserAnn(UserAnnotation& u) {
  u.path = r.ReadString();
  const size_t n = r.Count(kMaxVecItems, 2);
  if (r.failed_) {
    return;
  }
  u.segment_spans.resize(n);
  for (size_t i = 0; i < n; ++i) {
    u.segment_spans[i] = r.ReadSpan();
  }
  u.path_span = r.ReadSpan();
  u.span = r.ReadSpan();
  if (auto e = [&] {
        AstArenaPauseGuard pause;
        return ReadOptExpr();
      }()) {
    u.init = to_shared_expr(std::move(e));
  }
  u.resolved_struct = r.ReadString();
  u.canonical_value = r.ReadString();
  u.display_value = r.ReadString();
  if (auto e = [&] {
        AstArenaPauseGuard pause;
        return ReadOptExpr();
      }()) {
    u.evaluated = to_shared_expr(std::move(e));
  }
}

void AstReader::ReadUserAnns(std::vector<UserAnnotation>& v) {
  const size_t n = r.Count(kMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  v.resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadUserAnn(v[i]);
    if (r.failed_) {
      return;
    }
  }
}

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
      if (!site->unit || site->span.start >= site->span.end ||
          site->span.end > site->unit->source->text.size()) {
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

E AstReader::ReadOptExpr() {
  if (!r.ReadBool()) {
    return nullptr;
  }
  auto e = make_expr();
  ReadExpr(*e);
  if (r.failed_) {
    return nullptr;
  }
  return e;
}

void AstReader::ReadMatchValuePattern(MatchValuePattern& vp) {
  vp.low = ReadOptExpr();
  vp.high = ReadOptExpr();
  vp.span = r.ReadSpan();
  vp.exclusive = r.ReadBool();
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
  mp->kind = static_cast<MatchPattern::Kind>(k);
  mp->span = r.ReadSpan();
  mp->name = r.ReadString();
  ReadOptType(mp->struct_type);
  const size_t en = r.Count(kMaxVecItems, 3);
  if (r.failed_) {
    return nullptr;
  }
  mp->entries.resize(en);
  for (size_t i = 0; i < en; ++i) {
    mp->entries[i].key = r.ReadString();
    mp->entries[i].span = r.ReadSpan();
    if (r.ReadBool()) {
      mp->entries[i].sub = ReadMatchPattern();
      if (r.failed_) {
        return nullptr;
      }
    }
  }
  const size_t vn = r.Count(kMaxVecItems, 3);
  if (r.failed_) {
    return nullptr;
  }
  mp->values.resize(vn);
  for (size_t i = 0; i < vn; ++i) {
    ReadMatchValuePattern(mp->values[i]);
    if (r.failed_) {
      return nullptr;
    }
  }
  mp->bool_val = r.ReadBool();
  mp->arity = static_cast<size_t>(r.ReadVarUint());
  mp->rest = r.ReadBool();
  return mp;
}

void AstReader::ReadMatchArm(MatchArm& arm) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  arm.span = r.ReadSpan();
  arm.variant = r.ReadString();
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
  read_strs(arm.fields);
  read_strs(arm.bindings);
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    arm.field_indices.resize(n);
    for (size_t i = 0; i < n; ++i) {
      arm.field_indices[i] = static_cast<size_t>(r.ReadVarUint());
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    arm.symbols.resize(n);
    for (size_t i = 0; i < n; ++i) {
      arm.symbols[i] = static_cast<int>(r.ReadVarInt());
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    arm.types.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadType(arm.types[i], false);
    }
  }
  arm.variant_index = static_cast<size_t>(r.ReadVarUint());
  const uint8_t flags = r.ReadU8();
  arm.wildcard = (flags & (1u << 0)) != 0;
  arm.terminates = (flags & (1u << 1)) != 0;
  arm.positional = (flags & (1u << 2)) != 0;
  arm.is_struct_pattern = (flags & (1u << 3)) != 0;
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    arm.values.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadMatchValuePattern(arm.values[i]);
    }
  }
  if (r.ReadBool()) {
    arm.pattern = ReadMatchPattern();
    if (r.failed_) {
      return;
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    arm.payload_patterns.resize(n);
    for (size_t i = 0; i < n; ++i) {
      if (r.ReadBool()) {
        arm.payload_patterns[i] = ReadMatchPattern();
        if (r.failed_) {
          return;
        }
      }
    }
  }
  arm.or_group = static_cast<uint32_t>(r.ReadVarUint());
  {
    const size_t altn = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    arm.alternatives.resize(altn);
    for (size_t i = 0; i < altn; ++i) {
      auto& alt = arm.alternatives[i];
      alt.span = r.ReadSpan();
      alt.variant = r.ReadString();
      read_strs(alt.fields);
      read_strs(alt.bindings);
      const size_t apn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      alt.payload_patterns.resize(apn);
      for (size_t j = 0; j < apn; ++j) {
        if (r.ReadBool()) {
          alt.payload_patterns[j] = ReadMatchPattern();
          if (r.failed_) {
            return;
          }
        }
      }
      alt.positional = r.ReadBool();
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
    arm.field_paths.resize(n);
    for (size_t i = 0; i < n; ++i) {
      const size_t pn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      arm.field_paths[i].resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        arm.field_paths[i][j] = static_cast<size_t>(r.ReadVarUint());
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    arm.field_tests.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& ft = arm.field_tests[i];
      const size_t pn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      ft.path.resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        ft.path[j] = static_cast<size_t>(r.ReadVarUint());
      }
      const size_t rn = r.Count(kMaxVecItems, 2);
      if (r.failed_) {
        return;
      }
      ft.ranges.resize(rn);
      for (size_t j = 0; j < rn; ++j) {
        ft.ranges[j].low = r.ReadWide();
        ft.ranges[j].high = r.ReadWide();
      }
      ReadType(ft.type, false);
      ft.is_bool = r.ReadBool();
      ft.bool_val = r.ReadBool();
      ft.span = r.ReadSpan();
      ft.is_tag = r.ReadBool();
      ft.tag = static_cast<size_t>(r.ReadVarUint());
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    arm.drop_paths.resize(n);
    for (size_t i = 0; i < n; ++i) {
      const size_t pn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      arm.drop_paths[i].first.resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        arm.drop_paths[i].first[j] = static_cast<size_t>(r.ReadVarUint());
      }
      ReadType(arm.drop_paths[i].second, false);
    }
  }
  arm.guard = ReadOptExpr();
  arm.expr = ReadOptExpr();
  arm.body = ReadOptStmt();
  ReadTargetPreds(arm.target_conditions);
}

void AstReader::ReadExpr(Expr& e) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  const uint8_t k = r.ReadU8();
  const uint8_t lit = r.ReadU8();
  if (r.failed_ || k > static_cast<uint8_t>(Expr::PointerMethod) ||
      lit > static_cast<uint8_t>(Expr::Literal::DirEntries)) {
    r.Fail();
    return;
  }
  e.kind = static_cast<Expr::Kind>(k);
  e.literal = static_cast<Expr::Literal>(lit);
  e.span = r.ReadSpan();
  e.text = r.ReadString();
  const uint32_t flags = static_cast<uint32_t>(r.ReadVarUint());
  const uint16_t ext = r.ReadU16();
  if (r.failed_) {
    return;
  }
  e.parenthesized = (flags & (1u << 0)) != 0;
  e.raw_value_read = (flags & (1u << 1)) != 0;
  e.range_index = (flags & (1u << 2)) != 0;
  e.rest_defaults = (flags & (1u << 3)) != 0;
  e.type_args_on_type = (flags & (1u << 4)) != 0;
  e.self_spelled = (flags & (1u << 5)) != 0;
  e.params_pack = (flags & (1u << 6)) != 0;
  e.borrow_carried = (flags & (1u << 7)) != 0;
  e.is_place = (flags & (1u << 8)) != 0;
  e.mutable_place = (flags & (1u << 9)) != 0;
  e.redundant_cast = (flags & (1u << 11)) != 0;
  e.union_member = (flags & (1u << 12)) != 0;
  e.terminates = (flags & (1u << 13)) != 0;
  e.statement_match = (flags & (1u << 14)) != 0;
  e.operands_first = (flags & (1u << 15)) != 0;
  e.fresh_loan = (flags & (1u << 16)) != 0;
  e.carried_view = (flags & (1u << 17)) != 0;
  e.store_result = (flags & (1u << 18)) != 0;
  e.scoped_spawn = (flags & (1u << 19)) != 0;
  e.interpolation = (flags & (1u << 20)) != 0;
  e.prechecked = (flags & (1u << 21)) != 0;
  e.result_constructor = (flags & (1u << 22)) != 0;
  e.layout_query = (flags & (1u << 23)) != 0;
  e.embed_pending = (flags & (1u << 24)) != 0;
  e.moves_opaque_inputs = (flags & (1u << 25)) != 0;
  e.autoref = (flags & (1u << 26)) != 0;

  ReadType(e.type, false);
  if (ext & (1u << 0)) {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.args.resize(n);
    for (size_t i = 0; i < n; ++i) {
      e.args[i] = ReadOptExpr();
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
    e.arms.resize(n);
    for (size_t i = 0; i < n; ++i) {
      if (r.ReadBool()) {
        e.arms[i] = make_match_arm();
        ReadMatchArm(*e.arms[i]);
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
    e.count = std::move(c);
  }
  if (ext & (1u << 3)) {
    Type ct;
    ReadType(ct, false);
    e.cast_type = std::move(ct);
  }
  if (ext & (1u << 4)) {
    e.constant = r.ReadWide();
  }
  if (ext & (1u << 5)) {
    e.floating_constant = r.ReadF64();
  }
  if (ext & (1u << 6)) {
    e.symbol = static_cast<int>(r.ReadVarInt());
    e.dyn_slot = static_cast<int>(r.ReadVarInt());
    e.wrap = static_cast<int>(r.ReadVarInt());
  }
  if (ext & (1u << 7)) {
    e.link_name = r.ReadString();
  }
  if (ext & (1u << 8)) {
    e.type_args = ReadTypeArgs();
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
      made->generic = ResolveFn(ic.first);
      if (!made->generic) {
        r.Fail();
        return;
      }
      made->args = std::move(ic.second);
      e.instance_call = std::move(made);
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
        e.bound_interface = ResolveIface(bi).second;
        if (!e.bound_interface) {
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
        e.dyn_interface = ResolveIface(di).second;
        if (!e.dyn_interface) {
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
            made->generic = ResolveFn(ic.first);
            if (!made->generic) {
              r.Fail();
              return;
            }
            made->args = std::move(ic.second);
            (*vec)[i] = std::move(made);
          }
        }
        e.dyn_slot_calls = std::move(vec);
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
      e.bound_arguments = std::move(ba);
    }
  }
  if (need_efix && fixups) {
    fixups->expr_ptrs.push_back(std::move(efix));
  }
  if (ext & (1u << 11)) {
    if (r.ReadBool()) {
      e.borrow_source = static_cast<size_t>(r.ReadVarUint());
    }
    const size_t bfn = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.borrow_field.resize(bfn);
    for (size_t i = 0; i < bfn; ++i) {
      e.borrow_field[i] = static_cast<size_t>(r.ReadVarUint());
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
      e.borrow_sources_more = std::move(bm);
    }
    e.store_into = ReadStorePlan();
  }
  if (ext & (1u << 12)) {
    e.packed_align = r.ReadVarUint();
    e.bit_width = r.ReadVarUint();
    e.tree_depth = static_cast<size_t>(r.ReadVarUint());
    e.module_segments = static_cast<size_t>(r.ReadVarUint());
  }
  if (ext & (1u << 13)) {
    const size_t fnn = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.field_names.resize(fnn);
    for (size_t i = 0; i < fnn; ++i) {
      e.field_names[i] = r.ReadString();
    }
    const size_t fin = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.field_indices.resize(fin);
    for (size_t i = 0; i < fin; ++i) {
      e.field_indices[i] = static_cast<size_t>(r.ReadVarUint());
    }
  }
}

S AstReader::ReadOptStmt() {
  if (!r.ReadBool()) {
    return nullptr;
  }
  auto s = make_stmt();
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
  if (r.failed_ || k > static_cast<uint8_t>(Stmt::ConstFor)) {
    r.Fail();
    return;
  }
  s.kind = static_cast<Stmt::Kind>(k);
  const uint16_t flags = r.ReadU16();
  if (r.failed_) {
    return;
  }
  s.mutable_binding = (flags & (1u << 0)) != 0;
  s.value_first = (flags & (1u << 1)) != 0;
  s.unsafe_block = (flags & (1u << 2)) != 0;
  s.if_let_pattern = (flags & (1u << 3)) != 0;
  s.range_for = (flags & (1u << 4)) != 0;
  s.for_in = (flags & (1u << 5)) != 0;
  s.for_exclusive = (flags & (1u << 6)) != 0;
  s.for_enumerate = (flags & (1u << 7)) != 0;
  s.destructure_part = (flags & (1u << 8)) != 0;
  s.destructure_end = (flags & (1u << 9)) != 0;
  s.span = r.ReadSpan();
  s.symbol = static_cast<int>(r.ReadVarInt());
  s.loop_depth = static_cast<int>(r.ReadVarInt());
  s.name = r.ReadString();
  if (flags & (1u << 13)) {
    s.op = r.ReadString();
    s.label = r.ReadString();
  }
  if (flags & (1u << 10)) {
    auto d = std::make_shared<Stmt::Destructure>();
    ReadType(d->type, false);
    const size_t fn = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    d->fields.resize(fn);
    for (size_t i = 0; i < fn; ++i) {
      d->fields[i] = r.ReadString();
    }
    const size_t nn = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    d->names.resize(nn);
    for (size_t i = 0; i < nn; ++i) {
      d->names[i] = r.ReadString();
    }
    const size_t sn = r.Count(kMaxVecItems, 2);
    if (r.failed_) {
      return;
    }
    d->spans.resize(sn);
    for (size_t i = 0; i < sn; ++i) {
      d->spans[i] = r.ReadSpan();
    }
    const size_t in = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    d->indices.resize(in);
    for (size_t i = 0; i < in; ++i) {
      d->indices[i] = static_cast<size_t>(r.ReadVarUint());
    }
    d->arity = static_cast<size_t>(r.ReadVarUint());
    d->rest = r.ReadBool();
    d->tuple = r.ReadBool();
    d->allow_ref = r.ReadBool();
    s.destructure = std::move(d);
  }
  if (flags & (1u << 11)) {
    auto cf = std::make_shared<Stmt::ConstForInfo>();
    const uint8_t ck = r.ReadU8();
    if (ck > static_cast<uint8_t>(Stmt::ConstForInfo::Kind::MethodSig)) {
      r.Fail();
      return;
    }
    cf->kind = static_cast<Stmt::ConstForInfo::Kind>(ck);
    cf->var_name = r.ReadString();
    cf->var_span = r.ReadSpan();
    cf->param_name = r.ReadString();
    ReadGenericParams(cf->bounds);
    const size_t pn = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    cf->prefix_types.resize(pn);
    for (size_t i = 0; i < pn; ++i) {
      ReadType(cf->prefix_types[i], false);
    }
    ReadType(cf->target_type, false);
    ReadType(cf->field_type, false);
    cf->parent_variant_symbol = static_cast<int>(r.ReadVarInt());
    s.const_for = std::move(cf);
  }
  if (flags & (1u << 12)) {
    Type at;
    ReadType(at, false);
    s.annotation = std::move(at);
  }
  ReadType(s.type, false);
  s.expr = ReadOptExpr();
  s.condition = ReadOptExpr();
  s.place = ReadOptExpr();
  const size_t stn = r.Count(kMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  s.statements.resize(stn);
  for (size_t i = 0; i < stn; ++i) {
    s.statements[i] = ReadOptStmt();
    if (r.failed_) {
      return;
    }
  }
  s.body = ReadOptStmt();
  s.otherwise = ReadOptStmt();
  s.init = ReadOptStmt();
  s.increment = ReadOptStmt();
}

void AstReader::ReadReceiverView(ReceiverView& rv) {
  rv.active = r.ReadBool();
  const size_t n = r.Count(kMaxVecItems, 3);
  if (r.failed_) {
    return;
  }
  rv.entries.resize(n);
  for (size_t i = 0; i < n; ++i) {
    auto& e = rv.entries[i];
    const size_t fn = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.field_names.resize(fn);
    for (size_t j = 0; j < fn; ++j) {
      e.field_names[j] = r.ReadString();
    }
    const size_t fi = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.field_indices.resize(fi);
    for (size_t j = 0; j < fi; ++j) {
      e.field_indices[j] = static_cast<size_t>(r.ReadVarUint());
    }
    e.exclusive = r.ReadBool();
    e.span = r.ReadSpan();
  }
}

void AstReader::ReadFunction(Function& f, bool as_poll) {
  f.name = r.ReadString();
  f.link_name = r.ReadString();
  ReadBuiltinAnns(f.annotations);
  ReadUserAnns(f.user_annotations);
  f.inline_hint = r.ReadString();
  f.destructor_target = r.ReadString();
  f.borrow_from = r.ReadString();
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.borrow_from_fields.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.borrow_from_fields[i] = r.ReadString();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.borrow_field.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.borrow_field[i] = static_cast<size_t>(r.ReadVarUint());
    }
  }
  const uint8_t abi = r.ReadU8();
  if (abi > static_cast<uint8_t>(Agni::Abi::VectorCall)) {
    r.Fail();
    return;
  }
  f.abi = static_cast<Agni::Abi>(abi);
  f.dyn_slot = static_cast<int>(r.ReadVarInt());
  if (r.ReadBool()) {
    f.borrow_source = static_cast<size_t>(r.ReadVarUint());
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.borrow_from_more.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.borrow_from_more[i] = r.ReadString();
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
    f.borrow_sources_more = std::move(bsm);
  }
  f.receiver_view_span = r.ReadSpan();
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.receiver_view_entries.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.receiver_view_entries[i] = r.ReadString();
    }
  }
  ReadReceiverView(f.exported_receiver_view);
  ReadReceiverView(f.inferred_receiver_view);
  f.span = r.ReadSpan();
  const uint64_t flags = r.ReadVarUint();
  auto get_bit = [&](unsigned bit) {
    return (flags & (uint64_t{1} << bit)) != 0;
  };
  f.borrow_carried = get_bit(0);
  f.c_variadic = get_bit(1);
  f.public_symbol = get_bit(2);
  f.receiver = get_bit(3);
  f.linear_consumer = get_bit(4);
  f.fresh_loan = get_bit(5);
  f.carried_view = get_bit(6);
  f.foreign_symbol = get_bit(7);
  f.foreign_table = get_bit(8);
  // Ignore the former query bit (9), including in older snapshots.
  f.store_result = get_bit(10);
  f.scoped_spawn = get_bit(11);
  f.scope_entry = get_bit(12);
  f.scope_body = get_bit(13);
  f.unsafe_function = get_bit(14);
  f.const_fn = get_bit(15);
  f.const_ready = get_bit(16);
  f.package_only = get_bit(17);
  f.never_result = get_bit(18);
  f.instance = get_bit(19);
  f.body_portable = get_bit(20);
  f.summary_skipped = get_bit(21);
  f.poisoned = get_bit(22);
  f.sealed_builtin = get_bit(23);
  f.builtin = get_bit(24);
  f.default_body_template = get_bit(25);
  f.default_needs_record = get_bit(26);
  f.default_needs_enum = get_bit(27);
  f.has_default_body = get_bit(28);
  f.placeholder = get_bit(29);
  f.partial_body = get_bit(30);
  f.expression_body = get_bit(31);
  f.closure = get_bit(32);
  f.closure_scanned = get_bit(33);
  f.closure_rewritten = get_bit(34);
  f.receiver_view_written = get_bit(35);
  f.test = get_bit(36);
  f.test_serial = get_bit(37);
  f.bench = get_bit(38);
  f.panic_hook = get_bit(39);
  f.async_function = get_bit(40);
  f.infer_closure_result = get_bit(42);
  if ((as_poll && f.async_function) || get_bit(41)) {
    r.Fail();  // a poll is not an async fn; bit 41 (retired generator flag) is
               // never emitted
    return;
  }
  const uint8_t cabi = r.ReadU8();
  if (cabi > static_cast<uint8_t>(Function::CAbi::Local)) {
    r.Fail();
    return;
  }
  f.c_abi = static_cast<Function::CAbi>(cabi);
  f.store_into = ReadStorePlan();
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.target_features.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.target_features[i] = r.ReadString();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.inherited_target_features.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.inherited_target_features[i] = r.ReadString();
    }
  }
  ReadGenericParams(f.generics);
  ReadGenericParams(f.owner_bounds);
  f.owner_bounds_span = r.ReadSpan();
  f.owner_generics = static_cast<size_t>(r.ReadVarUint());
  ReadOptType(f.method_type);
  if (r.ReadBool()) {
    f.conformance_statement = static_cast<size_t>(r.ReadVarUint());
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.also_implements.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.also_implements[i] = static_cast<size_t>(r.ReadVarUint());
    }
  }
  ReadOptType(f.receiver_path);
  ReadOptType(f.conformance_qualifier);
  auto bi = ReadIfaceRef();
  auto di = ReadIfaceRef();
  auto dt = ReadFnRef();
  if (!bi.module_name.empty() || !di.module_name.empty() || dt.kind != 0) {
    if (fixups) {
      fixups->fn_ptrs.push_back(
          {&f, std::move(bi), std::move(di), std::move(dt)});
    } else {
      if (!bi.module_name.empty()) {
        f.bound_interface = ResolveIface(bi).second;
        if (!f.bound_interface) {
          r.Fail();
          return;
        }
      }
      if (!di.module_name.empty()) {
        f.dyn_interface = ResolveIface(di).second;
        if (!f.dyn_interface) {
          r.Fail();
          return;
        }
      }
      if (dt.kind != 0) {
        f.default_template = ResolveFn(dt);
        if (!f.default_template) {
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
    f.bound_arguments = std::move(ba);
  }
  ReadType(f.result, false);
  {
    const size_t n = r.Count(kMaxVecItems, 5);
    if (r.failed_) {
      return;
    }
    f.parameters.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& p = f.parameters[i];
      p.name = r.ReadString();
      ReadType(p.type, false);
      p.span = r.ReadSpan();
      p.mutable_binding = r.ReadBool();
      p.symbol = static_cast<int>(r.ReadVarInt());
      p.raw_address = r.ReadBool();
      p.params = r.ReadBool();
      p.pinning = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.replaces_parameters.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.replaces_parameters[i] = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 2);
    if (r.failed_) {
      return;
    }
    f.replacement_spans.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.replacement_spans[i] = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    f.replacement_calls.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& rc = f.replacement_calls[i];
      rc.callee = r.ReadString();
      rc.callee_parameter = static_cast<size_t>(r.ReadVarUint());
      rc.parameter = static_cast<size_t>(r.ReadVarUint());
      rc.span = r.ReadSpan();
    }
  }
  f.body = ReadOptStmt();
  if (f.infer_closure_result &&
      (!f.closure || !f.expression_body || as_poll || f.async_function ||
       !f.body || f.body->kind != Stmt::Block || f.body->statements.empty())) {
    r.Fail();
    return;
  }
  f.lazy_body = r.ReadSpan();
  ReadTargetPreds(f.target_conditions);
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.closure_outer.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.closure_outer[i] = r.ReadString();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.closure_moves.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.closure_moves[i] = r.ReadString();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    f.closure_captures.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& cap = f.closure_captures[i];
      cap.name = r.ReadString();
      const uint8_t cflags = r.ReadU8();
      cap.assigned = (cflags & (1u << 0)) != 0;
      cap.receiver = (cflags & (1u << 1)) != 0;
      cap.called = (cflags & (1u << 2)) != 0;
      cap.by_copy = (cflags & (1u << 3)) != 0;
      cap.written_through = (cflags & (1u << 4)) != 0;
      cap.moved = (cflags & (1u << 5)) != 0;
      cap.consumed = (cflags & (1u << 6)) != 0;
      cap.reborrow = r.ReadU8();
      const size_t mn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      cap.methods.resize(mn);
      for (size_t j = 0; j < mn; ++j) {
        cap.methods[j] = r.ReadString();
      }
      const size_t pn = r.Count(kMaxVecItems, 2);
      if (r.failed_) {
        return;
      }
      cap.passed.resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        cap.passed[j].first = r.ReadString();
        cap.passed[j].second = static_cast<size_t>(r.ReadVarUint());
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 2);
    if (r.failed_) {
      return;
    }
    f.partial_moves.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.partial_moves[i].first = static_cast<int>(r.ReadVarInt());
      const size_t pn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      f.partial_moves[i].second.resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        f.partial_moves[i].second[j] = static_cast<size_t>(r.ReadVarUint());
      }
    }
  }
  f.doc = r.ReadSpan();
  f.test_name = r.ReadString();
  f.test_panics = r.ReadString();
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.test_tags.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.test_tags[i] = r.ReadString();
    }
  }
  if (f.async_function && !as_poll) {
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
    if (poll->parameters.size() < 2u) {
      r.Fail();
      return;
    }
    fixups->async_fns.push_back({&f, std::move(op), std::move(poll)});
  }
}

void AstReader::ReadField(Field& f) {
  f.name = r.ReadString();
  ReadType(f.type, false);
  f.span = r.ReadSpan();
  f.public_symbol = r.ReadBool();
  f.package_only = r.ReadBool();
  f.doc = r.ReadSpan();
  ReadBuiltinAnns(f.annotations);
  ReadUserAnns(f.user_annotations);
  f.has_default = r.ReadBool();
}

void AstReader::ReadStructure(Structure& s, bool is_program_owned,
                              size_t struct_idx, Unit* fallback_std_unit) {
  auto dtor = ReadFnRef();
  if (dtor.kind != 0) {
    if (fixups) {
      fixups->struct_destructors.push_back({struct_idx, std::move(dtor)});
    } else {
      s.destructor = ResolveFn(dtor);
      if (!s.destructor) {
        r.Fail();
        return;
      }
    }
  }
  auto gunit = ReadUnitRef();
  if (!gunit.module_name.empty()) {
    if (fixups) {
      fixups->struct_generic_units.push_back({struct_idx, std::move(gunit)});
    } else {
      s.generic_unit = ResolveUnit(gunit);
      if (!s.generic_unit && fallback_std_unit) {
        s.generic_unit = fallback_std_unit;
      }
      if (!s.generic_unit) {
        r.Fail();
        return;
      }
    }
  } else if (!fixups && fallback_std_unit) {
    s.generic_unit = fallback_std_unit;
  }
  if (is_program_owned) {
    auto inst_of = ReadStructRef();
    if (!inst_of.module_name.empty()) {
      s.instance_of = ResolveStruct(inst_of);
      if (!s.instance_of) {
        r.Fail();
        return;
      }
    }
  }
  s.instance_depth = static_cast<size_t>(r.ReadVarUint());
  auto cl = ReadFnRef();
  if (cl.kind != 0) {
    if (fixups) {
      fixups->struct_closures.push_back({struct_idx, std::move(cl)});
    } else {
      s.closure = ResolveFn(cl);
      if (!s.closure) {
        r.Fail();
        return;
      }
    }
  }
  // G5.0: an operation type's async fn + frame. Only program-table entries
  // (`closure_environments`, resolved live) are operation types; a unit
  // structure naming one is corrupt. The async fn is a module fn (kind 1) that
  // is async.
  auto afn = ReadFnRef();
  if (afn.kind != 0) {
    if (fixups || afn.kind != 1) {
      r.Fail();
      return;
    }
    s.async_fn = ResolveFn(afn);
    if (!s.async_fn || !s.async_fn->async_function) {
      r.Fail();
      return;
    }
  }
  {
    const uint64_t states = r.ReadVarUint();
    if (r.failed_ || states > kMaxVecItems) {
      r.Fail();  // a state per await: bounded like any count, before narrowing
      return;
    }
    s.async_states = static_cast<size_t>(states);
  }
  {
    // Each slot is >= 3 bytes (three varints).
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    if ((n != 0 || s.async_states != 0) && !s.async_fn) {
      r.Fail();
      return;
    }
    s.async_slots.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& slot = s.async_slots[i];
      // Range-check every wire integer before narrowing it (G5.0 review N5).
      const int64_t symbol = r.ReadVarInt();
      const uint64_t value = r.ReadVarUint();
      const uint64_t flag = r.ReadVarUint();
      if (r.failed_ || symbol < std::numeric_limits<int>::min() ||
          symbol > std::numeric_limits<int>::max() || value >= kMaxVecItems ||
          flag > kMaxVecItems) {
        r.Fail();
        return;
      }
      slot.symbol = static_cast<int>(symbol);
      slot.value = static_cast<size_t>(value);
      slot.flag = flag == 0 ? SIZE_MAX : static_cast<size_t>(flag - 1);
    }
  }
  s.span = r.ReadSpan();
  s.doc = r.ReadSpan();
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    s.fields.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadField(s.fields[i]);
    }
  }
  // Lowering indexes the frame's fields by slot: every slot names a field, a
  // laid-out frame starts with its `$state` u32, and a drop flag is a bool
  // (G5.0). (A generic fn's template op is never laid out: no slots, fields =
  // its parameters.)
  if (!s.async_slots.empty() &&
      (s.fields.empty() || s.fields[0].name != "$state" ||
       !NamedAs(s.fields[0].type, "u32"))) {
    r.Fail();
    return;
  }
  for (const auto& slot : s.async_slots) {
    if (slot.value == 0 || slot.value >= s.fields.size() ||
        (slot.flag != SIZE_MAX &&
         (slot.flag == 0 || slot.flag >= s.fields.size() ||
          !NamedAs(s.fields[slot.flag].type, "bool")))) {
      r.Fail();
      return;
    }
  }
  ReadGenericParams(s.generics);
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    s.written_fields.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadType(s.written_fields[i], false);
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    s.instance_args.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadType(s.instance_args[i], false);
    }
  }
  ReadTargetPreds(s.target_conditions);
  ReadBuiltinAnns(s.annotations);
  ReadUserAnns(s.user_annotations);
  s.meta_annotation_targets = r.ReadU8();
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    s.c_enum_members.resize(n);
    for (size_t i = 0; i < n; ++i) {
      s.c_enum_members[i].name = r.ReadString();
      s.c_enum_members[i].value = r.ReadString();
      s.c_enum_members[i].span = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    s.linear_consumers.resize(n);
    for (size_t i = 0; i < n; ++i) {
      s.linear_consumers[i] = r.ReadString();
    }
  }
  s.name = r.ReadString();
  s.module_name = r.ReadString();
  ReadType(s.type, true);
  const uint32_t flags = static_cast<uint32_t>(r.ReadVarUint());
  s.public_symbol = (flags & (1u << 0)) != 0;
  s.poisoned = (flags & (1u << 1)) != 0;
  s.placeholder = (flags & (1u << 2)) != 0;
  s.c_layout = (flags & (1u << 3)) != 0;
  s.reflect = (flags & (1u << 4)) != 0;
  s.c_union = (flags & (1u << 5)) != 0;
  s.ref_struct = (flags & (1u << 6)) != 0;
  s.tuple = (flags & (1u << 7)) != 0;
  s.linear = (flags & (1u << 8)) != 0;
  s.closure_mutable = (flags & (1u << 9)) != 0;
  s.closure_once = (flags & (1u << 10)) != 0;
  s.distinct = (flags & (1u << 11)) != 0;
  s.c_enum = (flags & (1u << 12)) != 0;
  s.c_opaque = (flags & (1u << 13)) != 0;
  s.unsafe_share = (flags & (1u << 14)) != 0;
  s.unsafe_transfer = (flags & (1u << 15)) != 0;
  s.unsafe_reload_safe = (flags & (1u << 16)) != 0;
  s.not_share = (flags & (1u << 17)) != 0;
  s.not_transfer = (flags & (1u << 18)) != 0;
  s.not_reload_safe = (flags & (1u << 19)) != 0;
  s.not_copy = (flags & (1u << 20)) != 0;
  s.promised_copy = (flags & (1u << 21)) != 0;
  s.promised_plain = (flags & (1u << 22)) != 0;
  s.root_made = false;
  s.non_root_used = true;
  auto read_u8_vec = [&](std::vector<uint8_t>& v) {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    v.resize(n);
    for (size_t i = 0; i < n; ++i) {
      v[i] = r.ReadU8();
    }
  };
  read_u8_vec(s.share_needs);
  read_u8_vec(s.transfer_needs);
  read_u8_vec(s.reload_safe_needs);
  if (s.not_share) {
    s.not_share_span = r.ReadSpan();
  }
  if (s.not_transfer) {
    s.not_transfer_span = r.ReadSpan();
  }
  if (s.not_reload_safe) {
    s.not_reload_safe_span = r.ReadSpan();
  }
  if (s.not_copy) {
    s.not_copy_span = r.ReadSpan();
  }
  if (s.promised_copy) {
    s.promised_copy_span = r.ReadSpan();
    read_u8_vec(s.copy_needs);
    if (!s.copy_needs.empty() && s.copy_needs.size() > s.generics.size()) {
      r.Fail();
      return;
    }
  }
  if (s.promised_plain) {
    s.promised_plain_span = r.ReadSpan();
    read_u8_vec(s.plain_needs);
    if (!s.plain_needs.empty() && s.plain_needs.size() > s.generics.size()) {
      r.Fail();
      return;
    }
  }
  ReadCapFormulas(s.cap_formulas, s.generics.size());
  s.snapshot_hydrated = true;
}

void AstReader::ReadCapFormulas(CapFormulas& f, size_t param_count) {
  const bool valid = r.ReadBool();
  if (r.failed_ || !valid) {
    f = {};
    return;
  }
  const size_t node_count = r.Count(kMaxVecItems, 4);
  if (r.failed_ || node_count < 2) {
    r.Fail();
    return;
  }
  auto g = std::make_shared<CapFormulaGraph>();
  std::vector<uint32_t> local_to_id(node_count, 0);
  std::vector<uint32_t> depth(node_count, 0);
  local_to_id[0] = CapFormulaGraph::kFalse;
  local_to_id[1] = CapFormulaGraph::kTrue;
  for (size_t i = 2; i < node_count; ++i) {
    const uint8_t op = r.ReadU8();
    const uint8_t prop = r.ReadU8();
    const uint64_t param_idx = r.ReadVarUint();
    const uint64_t lhs = r.ReadVarUint();
    const uint64_t rhs = r.ReadVarUint();
    if (r.failed_ || op <= static_cast<uint8_t>(CapFormulaNode::ConstTrue) ||
        op > static_cast<uint8_t>(CapFormulaNode::Or)) {
      r.Fail();
      return;
    }
    const auto node_op = static_cast<CapFormulaNode::Op>(op);
    switch (node_op) {
      case CapFormulaNode::Param:
        if (param_idx >= param_count ||
            param_idx > std::numeric_limits<uint16_t>::max() ||
            prop >= kCapPropCount || lhs != 0 || rhs != 0) {
          r.Fail();
          return;
        }
        local_to_id[i] = g->make_param(static_cast<uint16_t>(param_idx),
                                       static_cast<CapProp>(prop));
        break;
      case CapFormulaNode::ParamIsOptional:
      case CapFormulaNode::ParamNotOptional:
        if (param_idx >= param_count ||
            param_idx > std::numeric_limits<uint16_t>::max() || prop != 0 ||
            lhs != 0 || rhs != 0) {
          r.Fail();
          return;
        }
        local_to_id[i] =
            g->make_param_opt(static_cast<uint16_t>(param_idx),
                              node_op == CapFormulaNode::ParamIsOptional);
        break;
      case CapFormulaNode::ParamNotLinear:
        if (param_idx >= param_count ||
            param_idx > std::numeric_limits<uint16_t>::max() || prop != 0 ||
            lhs != 0 || rhs != 0) {
          r.Fail();
          return;
        }
        local_to_id[i] =
            g->make_param_not_linear(static_cast<uint16_t>(param_idx));
        break;
      case CapFormulaNode::And:
        if (param_idx != 0 || prop != 0 || lhs >= i || rhs >= i) {
          r.Fail();
          return;
        }
        depth[i] = 1 + std::max(depth[lhs], depth[rhs]);
        if (depth[i] > kStdSnapshotMaxDepth) {
          r.Fail();
          return;
        }
        local_to_id[i] = g->make_and(local_to_id[lhs], local_to_id[rhs]);
        break;
      case CapFormulaNode::Or:
        if (param_idx != 0 || prop != 0 || lhs >= i || rhs >= i) {
          r.Fail();
          return;
        }
        depth[i] = 1 + std::max(depth[lhs], depth[rhs]);
        if (depth[i] > kStdSnapshotMaxDepth) {
          r.Fail();
          return;
        }
        local_to_id[i] = g->make_or(local_to_id[lhs], local_to_id[rhs]);
        break;
      default:
        r.Fail();
        return;
    }
  }
  f.graph = g;
  for (size_t p = 0; p < kCapPropCount; ++p) {
    const uint64_t root = r.ReadVarUint();
    if (r.failed_ || root >= node_count) {
      r.Fail();
      f = {};
      return;
    }
    f.props[p] = local_to_id[root];
  }
  f.valid = true;
}

void AstReader::ReadEnumeration(Enumeration& e, bool is_program_owned,
                                size_t enum_idx) {
  e.name = r.ReadString();
  e.module_name = r.ReadString();
  ReadType(e.type, true);
  e.span = r.ReadSpan();
  e.public_symbol = r.ReadBool();
  ReadOptType(e.repr_type);
  e.repr_span = r.ReadSpan();
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    e.variants.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& v = e.variants[i];
      v.name = r.ReadString();
      v.span = r.ReadSpan();
      const size_t fn = r.Count(kMaxVecItems, 4);
      if (r.failed_) {
        return;
      }
      v.fields.resize(fn);
      for (size_t j = 0; j < fn; ++j) {
        ReadField(v.fields[j]);
      }
      v.doc = r.ReadSpan();
      v.wraps = r.ReadBool();
      ReadTargetPreds(v.target_conditions);
      v.inactive = r.ReadBool();
      ReadUserAnns(v.user_annotations);
      if (auto ex = [&] {
            AstArenaPauseGuard pause;
            return ReadOptExpr();
          }()) {
        v.discriminant = to_shared_expr(std::move(ex));
      }
      v.has_discriminant = r.ReadBool();
      v.discriminant_value = r.ReadWide();
    }
  }
  ReadBuiltinAnns(e.annotations);
  ReadUserAnns(e.user_annotations);
  ReadGenericParams(e.generics);
  auto gunit = ReadUnitRef();
  if (!gunit.module_name.empty()) {
    if (fixups) {
      fixups->enum_generic_units.push_back({enum_idx, std::move(gunit)});
    } else {
      e.generic_unit = ResolveUnit(gunit);
      if (!e.generic_unit) {
        r.Fail();
        return;
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.written_fields.resize(n);
    for (size_t i = 0; i < n; ++i) {
      const size_t fn = r.Count(kMaxVecItems, 3);
      if (r.failed_) {
        return;
      }
      e.written_fields[i].resize(fn);
      for (size_t j = 0; j < fn; ++j) {
        ReadType(e.written_fields[i][j], false);
      }
    }
  }
  if (is_program_owned) {
    auto inst_of = ReadEnumRef();
    if (!inst_of.module_name.empty()) {
      e.instance_of = ResolveEnum(inst_of);
      if (!e.instance_of) {
        r.Fail();
        return;
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    e.instance_args.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadType(e.instance_args[i], false);
    }
  }
  e.instance_depth = static_cast<size_t>(r.ReadVarUint());
  auto dtor = ReadFnRef();
  if (dtor.kind != 0) {
    if (fixups) {
      fixups->enum_destructors.push_back({enum_idx, std::move(dtor)});
    } else {
      e.destructor = ResolveFn(dtor);
      if (!e.destructor) {
        r.Fail();
        return;
      }
    }
  }
  ReadTargetPreds(e.target_conditions);
  const uint16_t flags = r.ReadU16();
  e.ref_enum = (flags & (1u << 0)) != 0;
  e.linear = (flags & (1u << 1)) != 0;
  e.poisoned = (flags & (1u << 2)) != 0;
  e.placeholder = (flags & (1u << 3)) != 0;
  e.unsafe_share = (flags & (1u << 4)) != 0;
  e.unsafe_transfer = (flags & (1u << 5)) != 0;
  e.unsafe_reload_safe = (flags & (1u << 6)) != 0;
  e.not_share = (flags & (1u << 7)) != 0;
  e.not_transfer = (flags & (1u << 8)) != 0;
  e.not_reload_safe = (flags & (1u << 9)) != 0;
  e.not_copy = (flags & (1u << 10)) != 0;
  e.promised_copy = (flags & (1u << 11)) != 0;
  e.promised_plain = (flags & (1u << 12)) != 0;
  e.root_made = false;
  e.non_root_used = true;
  e.import_phase = static_cast<int>(r.ReadVarInt());
  e.reclaim = false;
  e.root_seen = false;
  e.post_check_only = false;
  e.doc = r.ReadSpan();
  auto read_u8_vec = [&](std::vector<uint8_t>& v) {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    v.resize(n);
    for (size_t i = 0; i < n; ++i) {
      v[i] = r.ReadU8();
    }
  };
  read_u8_vec(e.share_needs);
  read_u8_vec(e.transfer_needs);
  read_u8_vec(e.reload_safe_needs);
  if (e.not_share) {
    e.not_share_span = r.ReadSpan();
  }
  if (e.not_transfer) {
    e.not_transfer_span = r.ReadSpan();
  }
  if (e.not_reload_safe) {
    e.not_reload_safe_span = r.ReadSpan();
  }
  if (e.not_copy) {
    e.not_copy_span = r.ReadSpan();
  }
  if (e.promised_copy) {
    e.promised_copy_span = r.ReadSpan();
    read_u8_vec(e.copy_needs);
    if (!e.copy_needs.empty() && e.copy_needs.size() > e.generics.size()) {
      r.Fail();
      return;
    }
  }
  if (e.promised_plain) {
    e.promised_plain_span = r.ReadSpan();
    read_u8_vec(e.plain_needs);
    if (!e.plain_needs.empty() && e.plain_needs.size() > e.generics.size()) {
      r.Fail();
      return;
    }
  }
  ReadCapFormulas(e.cap_formulas, e.generics.size());
  e.snapshot_hydrated = true;
}

void AstReader::ReadAssocType(AssociatedType& a) {
  a.name = r.ReadString();
  ReadOptType(a.type);
  a.span = r.ReadSpan();
  ReadOptType(a.resolved);
  a.ref = r.ReadBool();
  a.doc = r.ReadSpan();
  a.head = static_cast<size_t>(r.ReadVarUint());
  ReadGenericParams(a.bound);
  a.bound_resolved = r.ReadBool();
}

void AstReader::ReadAssocConst(AssociatedConst& c) {
  c.name = r.ReadString();
  ReadType(c.type, false);
  c.span = r.ReadSpan();
  c.doc = r.ReadSpan();
  c.head = static_cast<size_t>(r.ReadVarUint());
  ReadOptType(c.resolved);
}

void AstReader::ReadUnitBlob(Module& m, std::vector<Span>& inactive_spans) {
  m.name = r.ReadString();
  m.doc = r.ReadSpan();
  m.inactive = r.ReadBool();
  ReadTargetPreds(m.target_conditions);
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    m.condition_inputs.resize(n);
    for (size_t i = 0; i < n; ++i) {
      m.condition_inputs[i] = r.ReadString();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 2);
    if (r.failed_) {
      return;
    }
    inactive_spans.resize(n);
    for (size_t i = 0; i < n; ++i) {
      inactive_spans[i] = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    if (fixups) {
      fixups->implicit_import_modules.resize(n);
      for (size_t i = 0; i < n; ++i) {
        fixups->implicit_import_modules[i] = r.ReadString();
      }
    } else {
      for (size_t i = 0; i < n; ++i) {
        (void)r.ReadString();
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    m.imports.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& imp = m.imports[i];
      imp.path = r.ReadString();
      imp.alias = r.ReadString();
      imp.span = r.ReadSpan();
      ReadTargetPreds(imp.target_conditions);
      imp.public_symbol = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    m.std_only.resize(n);
    for (size_t i = 0; i < n; ++i) {
      m.std_only[i].first = r.ReadString();
      m.std_only[i].second = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    m.pkg_only.resize(n);
    for (size_t i = 0; i < n; ++i) {
      m.pkg_only[i].first = r.ReadString();
      m.pkg_only[i].second = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.structures.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadStructure(m.structures[i], false, i);
      if (r.failed_) {
        return;
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.enumerations.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadEnumeration(m.enumerations[i], false, i);
      if (r.failed_) {
        return;
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.interfaces.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& iface = m.interfaces[i];
      iface.name = r.ReadString();
      iface.module_name = r.ReadString();
      iface.span = r.ReadSpan();
      iface.public_symbol = r.ReadBool();
      ReadGenericParams(iface.generics);
      const size_t rn = r.Count(kMaxVecItems, 8);
      if (r.failed_) {
        return;
      }
      iface.requirements.resize(rn);
      for (size_t j = 0; j < rn; ++j) {
        ReadFunction(iface.requirements[j]);
        if (r.failed_) {
          return;
        }
      }
      const size_t tn = r.Count(kMaxVecItems, 4);
      if (r.failed_) {
        return;
      }
      iface.types.resize(tn);
      for (size_t j = 0; j < tn; ++j) {
        ReadAssocType(iface.types[j]);
        if (r.failed_) {
          return;
        }
      }
      const size_t cn = r.Count(kMaxVecItems, 4);
      if (r.failed_) {
        return;
      }
      iface.constants.resize(cn);
      for (size_t j = 0; j < cn; ++j) {
        ReadAssocConst(iface.constants[j]);
        if (r.failed_) {
          return;
        }
      }
      ReadTargetPreds(iface.target_conditions);
      iface.poisoned = r.ReadBool();
      iface.placeholder = r.ReadBool();
      iface.unsafe_interface = r.ReadBool();
      iface.doc = r.ReadSpan();
      ReadBuiltinAnns(iface.annotations);
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.functions.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadFunction(m.functions[i]);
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
    m.synthesized_methods.resize(n);
    for (size_t i = 0; i < n; ++i) {
      if (r.ReadBool()) {
        m.synthesized_methods[i] = std::make_unique<Function>();
        ReadFunction(*m.synthesized_methods[i]);
        if (r.failed_) {
          return;
        }
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.constants.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& c = m.constants[i];
      c.name = r.ReadString();
      c.link_name = r.ReadString();
      ReadType(c.type, false);
      c.expr = ReadOptExpr();
      c.span = r.ReadSpan();
      c.public_symbol = r.ReadBool();
      c.symbol = static_cast<int>(r.ReadVarInt());
      ReadTargetPreds(c.target_conditions);
      c.poisoned = r.ReadBool();
      c.placeholder = r.ReadBool();
      c.late = r.ReadBool();
      c.doc = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.aliases.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& al = m.aliases[i];
      al.name = r.ReadString();
      ReadType(al.target, false);
      al.span = r.ReadSpan();
      al.public_symbol = r.ReadBool();
      ReadTargetPreds(al.target_conditions);
      ReadGenericParams(al.generics);
      ReadOptType(al.resolved);
      al.active = r.ReadBool();
      al.level = static_cast<size_t>(r.ReadVarUint());
      al.depth = static_cast<size_t>(r.ReadVarUint());
      al.result_positions = static_cast<size_t>(r.ReadVarUint());
      al.poisoned = r.ReadBool();
      al.placeholder = r.ReadBool();
      al.doc = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.globals.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& g = m.globals[i];
      g.name = r.ReadString();
      g.span = r.ReadSpan();
      ReadOptType(g.annotation);
      g.initializer = ReadOptExpr();
      ReadType(g.type, false);
      g.link_name = r.ReadString();
      ReadTargetPreds(g.target_conditions);
      ReadBuiltinAnns(g.annotations);
      ReadUserAnns(g.user_annotations);
      g.meta_annotation_targets = r.ReadU8();
      g.doc = r.ReadSpan();
      const uint16_t gflags = r.ReadU16();
      g.mutable_binding = (gflags & (1u << 0)) != 0;
      g.public_symbol = (gflags & (1u << 1)) != 0;
      g.c_extern = (gflags & (1u << 2)) != 0;
      g.dllimport = (gflags & (1u << 3)) != 0;
      g.poisoned = (gflags & (1u << 4)) != 0;
      g.is_static = (gflags & (1u << 5)) != 0;
      g.writable = (gflags & (1u << 6)) != 0;
      g.per_thread = (gflags & (1u << 7)) != 0;
      g.size = r.ReadVarUint();
      g.align = r.ReadVarUint();
      g.image = r.ReadRawString();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.statement_records.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& sr = m.statement_records[i];
      ReadType(sr.interface_type, false);
      ReadType(sr.target, false);
      sr.span = r.ReadSpan();
      sr.interface_span = r.ReadSpan();
      sr.target_span = r.ReadSpan();
      const size_t tn = r.Count(kMaxVecItems, 4);
      if (r.failed_) {
        return;
      }
      sr.types.resize(tn);
      for (size_t j = 0; j < tn; ++j) {
        ReadAssocType(sr.types[j]);
      }
      ReadTargetPreds(sr.target_conditions);
      ReadGenericParams(sr.statement_generics);
      ReadOptType(sr.resolved_target);
      sr.poisoned = r.ReadBool();
      sr.unsafe_marker = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.conformances.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& cd = m.conformances[i];
      ReadType(cd.interface_type, false);
      ReadType(cd.target, false);
      cd.span = r.ReadSpan();
      cd.interface_span = r.ReadSpan();
      cd.target_span = r.ReadSpan();
      cd.unsafe_marker = r.ReadBool();
      cd.negated = r.ReadBool();
      cd.statement_span = r.ReadSpan();
      cd.statement = r.ReadBool();
      ReadTargetPreds(cd.target_conditions);
      ReadGenericParams(cd.statement_generics);
      cd.doc = r.ReadSpan();
      ReadOptType(cd.resolved_target);
      if (r.ReadBool()) {
        cd.statement_record = static_cast<size_t>(r.ReadVarUint());
      }
      if (r.ReadBool()) {
        cd.owner = static_cast<size_t>(r.ReadVarUint());
      }
      cd.owner_enumeration = r.ReadBool();
      cd.poisoned = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.associated_definitions.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& ad = m.associated_definitions[i];
      ReadType(ad.owner, false);
      ReadOptType(ad.interface);
      ad.name = r.ReadString();
      ReadType(ad.type, false);
      ad.span = r.ReadSpan();
      ReadTargetPreds(ad.target_conditions);
      ReadOptType(ad.resolved);
      ad.statement = r.ReadBool();
      ad.poisoned = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    m.explicit_owner_args.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& eo = m.explicit_owner_args[i];
      eo.owner = r.ReadString();
      eo.suggestion = r.ReadString();
      eo.span = r.ReadSpan();
      const size_t rn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      eo.respell.resize(rn);
      for (size_t j = 0; j < rn; ++j) {
        eo.respell[j] = r.ReadString();
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    m.static_asserts.resize(n);
    for (size_t i = 0; i < n; ++i) {
      m.static_asserts[i].expr = ReadOptExpr();
      m.static_asserts[i].span = r.ReadSpan();
      ReadTargetPreds(m.static_asserts[i].target_conditions);
    }
  }
}

}  // namespace crux::snapshot_internal
