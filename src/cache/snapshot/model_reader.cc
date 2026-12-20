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
#include "capability_graph.hpp"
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
bool named_as(const Type& type, std::string_view name) {
  return type.form == Type::Named && type.name == name;
}

struct DepthGuard {
  BinReader& r;
  bool ok;
  explicit DepthGuard(BinReader& reader)
      : r(reader), ok(reader.enter_depth()) {}
  ~DepthGuard() {
    if (ok) {
      r.leave_depth();
    }
  }
  DepthGuard(const DepthGuard&) = delete;
  DepthGuard& operator=(const DepthGuard&) = delete;
};

}  // namespace

// A live unit's function named by `ref` (kind 1 / 2 / 3), else null. Kind 3 =
// the poll of `module.functions[fn_idx]` (G5.0), attached by hydration before
// any ref resolves.
Function* resolve_unit_fn(Unit& u, const SnapFnRef& ref) {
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

SnapUnitRef AstReader::read_unit_ref() { return SnapUnitRef{r.str()}; }

SnapIfaceRef AstReader::read_iface_ref() {
  const uint8_t present = r.u8();
  if (r.failed || present == 0) {
    return {};
  }
  if (present != 1) {
    r.fail();
    return {};
  }
  SnapIfaceRef ref;
  ref.module_name = r.str();
  ref.iface_idx = static_cast<uint32_t>(r.varu());
  return ref;
}

SnapFnRef AstReader::read_fn_ref(bool* wrapped) {
  auto kind = r.u8();
  if (kind == 4 && wrapped) {
    *wrapped = true;
    kind = r.u8();
    if (kind == 0) {
      r.fail();
    }
  }
  if (r.failed || kind == 0) {
    return {};
  }
  if (kind != 1 && kind != 2 && kind != 3) {
    r.fail();
    return {};
  }
  SnapFnRef ref;
  ref.kind = kind;
  ref.module_name = r.str();
  ref.fn_idx = static_cast<uint32_t>(r.varu());
  return ref;
}

SnapStructRef AstReader::read_struct_ref() {
  const uint8_t present = r.u8();
  if (r.failed || present == 0) {
    return {};
  }
  if (present != 1 && present != 2) {
    r.fail();
    return {};
  }
  SnapStructRef ref;
  ref.module_name = r.str();
  if (present == 2) {
    ref.env_name = r.str();
    if (!r.failed && (ref.module_name.empty() || ref.env_name.empty())) {
      r.fail();
    }
    return ref;
  }
  ref.struct_idx = static_cast<uint32_t>(r.varu());
  return ref;
}

SnapEnumRef AstReader::read_enum_ref() {
  const uint8_t present = r.u8();
  if (r.failed || present == 0) {
    return {};
  }
  if (present != 1) {
    r.fail();
    return {};
  }
  SnapEnumRef ref;
  ref.module_name = r.str();
  ref.enum_idx = static_cast<uint32_t>(r.varu());
  return ref;
}

SnapConstRef AstReader::read_const_ref() {
  const uint8_t present = r.u8();
  if (r.failed || present == 0) {
    return {};
  }
  if (present != 1) {
    r.fail();
    return {};
  }
  SnapConstRef ref;
  ref.module_name = r.str();
  ref.const_idx = static_cast<uint32_t>(r.varu());
  return ref;
}

Unit* AstReader::resolve_unit(const SnapUnitRef& ref) const {
  if (ref.module_name.empty() || !live_by_mod || !live_program) {
    return nullptr;
  }
  const auto it = live_by_mod->find(ref.module_name);
  if (it == live_by_mod->end()) {
    return nullptr;
  }
  return live_program->units[it->second].get();
}

std::pair<Unit*, const Interface*> AstReader::resolve_iface(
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

Function* AstReader::resolve_fn(const SnapFnRef& ref) const {
  if (ref.kind == 0 || ref.module_name.empty() || !live_by_mod ||
      !live_program) {
    return nullptr;
  }
  const auto it = live_by_mod->find(ref.module_name);
  if (it == live_by_mod->end()) {
    return nullptr;
  }
  Unit* u = live_program->units[it->second].get();
  return resolve_unit_fn(*u, ref);
}

const Structure* AstReader::resolve_struct(const SnapStructRef& ref) const {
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

const Enumeration* AstReader::resolve_enum(const SnapEnumRef& ref) const {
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

const Constant* AstReader::resolve_const(const SnapConstRef& ref) const {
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

void AstReader::read_target_pred(TargetPredicate& p) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  const uint8_t k = r.u8();
  if (k > static_cast<uint8_t>(TargetPredicate::Not)) {
    r.fail();
    return;
  }
  p.kind = static_cast<TargetPredicate::Kind>(k);
  p.predicate = r.str();
  p.value = r.str();
  p.span = r.span();
  const size_t n = r.count(max_vec_items, 4);
  if (r.failed) {
    return;
  }
  p.children.resize(n);
  for (size_t i = 0; i < n; ++i) {
    read_target_pred(p.children[i]);
    if (r.failed) {
      return;
    }
  }
}

void AstReader::read_target_preds(std::vector<TargetPredicate>& v) {
  const size_t n = r.count(max_vec_items, 4);
  if (r.failed) {
    return;
  }
  v.resize(n);
  for (size_t i = 0; i < n; ++i) {
    read_target_pred(v[i]);
    if (r.failed) {
      return;
    }
  }
}

void AstReader::read_builtin_ann(BuiltinAnnotation& a) {
  a.space = r.str();
  a.name = r.str();
  if (r.b()) {
    a.number = static_cast<unsigned long long>(r.varu());
  }
  if (r.b()) {
    a.text = r.str();
  }
  a.span = r.span();
  const size_t n = r.count(max_vec_items, 1);
  if (r.failed) {
    return;
  }
  a.more_texts.resize(n);
  for (size_t i = 0; i < n; ++i) {
    a.more_texts[i] = r.str();
  }
  if (r.b()) {
    a.constant = r.str();
  }
  a.constant_span = r.span();
}

void AstReader::read_builtin_anns(std::vector<BuiltinAnnotation>& v) {
  const size_t n = r.count(max_vec_items, 4);
  if (r.failed) {
    return;
  }
  v.resize(n);
  for (size_t i = 0; i < n; ++i) {
    read_builtin_ann(v[i]);
    if (r.failed) {
      return;
    }
  }
}

void AstReader::read_user_ann(UserAnnotation& u) {
  u.path = r.str();
  const size_t n = r.count(max_vec_items, 2);
  if (r.failed) {
    return;
  }
  u.segment_spans.resize(n);
  for (size_t i = 0; i < n; ++i) {
    u.segment_spans[i] = r.span();
  }
  u.path_span = r.span();
  u.span = r.span();
  if (auto e = [&] {
        AstArenaPauseGuard pause;
        return read_opt_expr();
      }()) {
    u.init = to_shared_expr(std::move(e));
  }
  u.resolved_struct = r.str();
  u.canonical_value = r.str();
  u.display_value = r.str();
  if (auto e = [&] {
        AstArenaPauseGuard pause;
        return read_opt_expr();
      }()) {
    u.evaluated = to_shared_expr(std::move(e));
  }
}

void AstReader::read_user_anns(std::vector<UserAnnotation>& v) {
  const size_t n = r.count(max_vec_items, 4);
  if (r.failed) {
    return;
  }
  v.resize(n);
  for (size_t i = 0; i < n; ++i) {
    read_user_ann(v[i]);
    if (r.failed) {
      return;
    }
  }
}

void AstReader::read_type_arg(TypeArgument& a) {
  read_type(a.type, false);
  if (auto e = [&] {
        AstArenaPauseGuard pause;
        return read_opt_expr();
      }()) {
    a.value = to_shared_expr(std::move(e));
  }
  a.span = r.span();
  a.resolved = r.b();
}

std::shared_ptr<const TypeArguments> AstReader::read_type_args() {
  const size_t n = r.count(max_vec_items, 4);
  if (r.failed) {
    return nullptr;
  }
  auto vec = std::make_shared<TypeArguments>();
  vec->resize(n);
  for (size_t i = 0; i < n; ++i) {
    read_type_arg((*vec)[i]);
    if (r.failed) {
      return nullptr;
    }
  }
  return vec;
}

void AstReader::read_type(Type& t, bool own_traits) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  const uint16_t flags = r.u16();
  if (r.failed) {
    return;
  }
  const uint8_t form = static_cast<uint8_t>(flags & 0x0Fu);
  if (form > static_cast<uint8_t>(Type::Tuple)) {
    r.fail();
    return;
  }
  t.form = static_cast<Type::Form>(form);
  t.self_spelled = (flags & (1u << 4)) != 0;
  t.name = r.type_name();
  if (flags & (1u << 14)) {
    t.parameter_scope = r.str();
  }
  t.length = (flags & (1u << 5)) != 0 ? r.varu() : 0;
  if (flags & (1u << 6)) {
    t.length_text = r.str();
  }
  if (flags & (1u << 7)) {
    t.spelling = r.str();
  }
  if (flags & (1u << 8)) {
    AstArenaPauseGuard pause;
    auto ex = std::make_shared<Expr>();
    read_expr(*ex);
    t.length_expr = std::move(ex);
  }
  if (flags & (1u << 9)) {
    auto el = std::make_shared<Type>();
    read_type(*el, false);
    t.element = std::move(el);
  }
  if (flags & (1u << 10)) {
    auto er = std::make_shared<Type>();
    read_type(*er, false);
    t.error = std::move(er);
  }
  if (flags & (1u << 11)) {
    const auto packed = r.varu();
    if ((packed >> 20) > static_cast<uint64_t>(LiteralRole::WText)) {
      r.fail();
      return;
    }
    const auto tbits = static_cast<uint32_t>(packed);
    if (own_traits) {
      t.traits = std::make_shared<TypeTraits>(unpack_traits(tbits));
    } else {
      t.traits = r.intern_traits(tbits);
    }
  }
  if (flags & (1u << 12)) {
    t.args = read_type_args();
  }
  if (flags & (1u << 13)) {
    const size_t n = r.count(max_vec_items, 3);
    if (r.failed) {
      return;
    }
    auto ps = std::make_shared<std::vector<Type>>();
    ps->resize(n);
    for (size_t i = 0; i < n; ++i) {
      read_type((*ps)[i], false);
      if (r.failed) {
        return;
      }
    }
    t.params = std::move(ps);
  }
}

void AstReader::read_opt_type(OptionalType& ot) {
  if (r.b()) {
    Type t;
    read_type(t, false);
    ot = std::move(t);
  } else {
    ot.reset();
  }
}

void AstReader::read_generic_param(GenericParam& g) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  g.name = r.str();
  g.span = r.span();
  const size_t bn = r.count(max_vec_items, 1);
  if (r.failed) {
    return;
  }
  g.bounds.resize(bn);
  for (size_t i = 0; i < bn; ++i) {
    g.bounds[i] = r.str();
  }
  read_opt_type(g.const_type);
  read_opt_type(g.default_type);
  read_type(g.type, false);
  const size_t in = r.count(max_vec_items, 1);
  if (r.failed) {
    return;
  }
  if (in > 0) {
    std::vector<SnapIfaceRef> refs(in);
    for (size_t i = 0; i < in; ++i) {
      refs[i] = read_iface_ref();
    }
    if (fixups) {
      fixups->generic_param_ifaces.push_back({&g, std::move(refs)});
    } else if (live_by_mod && live_program) {
      g.interfaces.reserve(in);
      for (const auto& ref : refs) {
        const auto resolved = resolve_iface(ref);
        if (!resolved.second) {
          r.fail();
          return;
        }
        g.interfaces.push_back(resolved);
      }
    }
  }
  const uint16_t flags = r.u16();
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
    auto unit = read_unit_ref();
    auto site = std::make_shared<ValueRequirement>();
    site->span = r.span();
    const auto kind = r.u8();
    if (kind > ValueRequirement::OwnerPayload) {
      r.fail();
      return;
    }
    site->kind = static_cast<ValueRequirement::Kind>(kind);
    if (fixups) {
      fixups->value_requirements.push_back({site, std::move(unit)});
    } else {
      site->unit = resolve_unit(unit);
      if (!site->unit || site->span.start >= site->span.end ||
          site->span.end > site->unit->source->text.size()) {
        r.fail();
        return;
      }
    }
    g.requires_value = std::move(site);
  }

  const size_t ban = r.count(max_vec_items, 1);
  if (r.failed) {
    return;
  }
  g.bound_args.resize(ban);
  for (size_t i = 0; i < ban; ++i) {
    if (r.b()) {
      g.bound_args[i] = read_type_args();
      if (r.failed) {
        return;
      }
    }
  }
  const size_t ian = r.count(max_vec_items, 1);
  if (r.failed) {
    return;
  }
  g.interface_args.resize(ian);
  for (size_t i = 0; i < ian; ++i) {
    const size_t tn = r.count(max_vec_items, 3);
    if (r.failed) {
      return;
    }
    g.interface_args[i].resize(tn);
    for (size_t j = 0; j < tn; ++j) {
      read_type(g.interface_args[i][j], false);
      if (r.failed) {
        return;
      }
    }
  }
  read_opt_type(g.fn_bound);
  read_opt_type(g.fn_signature);
  const size_t members = r.count(max_vec_items, 2);
  if (r.failed) {
    return;
  }
  g.result_members.resize(members);
  for (auto& member : g.result_members) {
    member.name = r.str();
    bool wrapped = false;
    auto target = read_fn_ref(&wrapped);
    if (target.kind != 0) {
      if (!fixups) {
        r.fail();
        return;
      }
      member.parameter = static_cast<size_t>(r.varu());
      if (wrapped) {
        Type wrapper;
        read_type(wrapper, false);
        member.wrapper = std::move(wrapper);
      }
      fixups->result_members.push_back({&member, std::move(target)});
    }
  }
  const size_t pn = r.count(max_vec_items, 4);
  if (r.failed) {
    return;
  }
  g.projections.resize(pn);
  for (size_t i = 0; i < pn; ++i) {
    read_generic_param(g.projections[i]);
    if (r.failed) {
      return;
    }
  }
}

void AstReader::read_generic_params(std::vector<GenericParam>& v) {
  const size_t n = r.count(max_vec_items, 4);
  if (r.failed) {
    return;
  }
  v.resize(n);
  for (size_t i = 0; i < n; ++i) {
    read_generic_param(v[i]);
    if (r.failed) {
      return;
    }
  }
}

StorePlan AstReader::read_store_plan() {
  if (!r.b()) {
    return nullptr;
  }
  const size_t n = r.count(max_vec_items, 3);
  if (r.failed) {
    return nullptr;
  }
  auto vec = std::make_shared<std::vector<StoreInto>>();
  vec->resize(n);
  for (size_t i = 0; i < n; ++i) {
    auto& si = (*vec)[i];
    si.dest = static_cast<size_t>(r.varu());
    const uint8_t flags = r.u8();
    si.exact = (flags & 1u) != 0;
    si.whole = (flags & 2u) != 0;
    si.opaque = (flags & 4u) != 0;
    const size_t sn = r.count(max_vec_items, 2);
    if (r.failed) {
      return nullptr;
    }
    si.sources.resize(sn);
    for (size_t j = 0; j < sn; ++j) {
      si.sources[j].index = static_cast<size_t>(r.varu());
      const uint8_t sk = r.u8();
      if (sk > static_cast<uint8_t>(StoreInto::Other)) {
        r.fail();
        return nullptr;
      }
      si.sources[j].kind = static_cast<StoreInto::Kind>(sk);
    }
  }
  return vec;
}

std::pair<SnapFnRef, std::vector<Type>> AstReader::read_instance_call_raw() {
  std::pair<SnapFnRef, std::vector<Type>> out;
  out.first = read_fn_ref();
  const size_t n = r.count(max_vec_items, 3);
  if (r.failed) {
    return out;
  }
  out.second.resize(n);
  for (size_t i = 0; i < n; ++i) {
    read_type(out.second[i], false);
    if (r.failed) {
      return out;
    }
  }
  return out;
}

E AstReader::read_opt_expr() {
  if (!r.b()) {
    return nullptr;
  }
  auto e = make_expr();
  read_expr(*e);
  if (r.failed) {
    return nullptr;
  }
  return e;
}

void AstReader::read_match_value_pattern(MatchValuePattern& vp) {
  vp.low = read_opt_expr();
  vp.high = read_opt_expr();
  vp.span = r.span();
  vp.exclusive = r.b();
}

std::shared_ptr<MatchPattern> AstReader::read_match_pattern() {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return nullptr;
  }
  AstArenaPauseGuard pause;
  auto mp = std::make_shared<MatchPattern>();
  const uint8_t k = r.u8();
  if (k > static_cast<uint8_t>(MatchPattern::Kind::Variant)) {
    r.fail();
    return nullptr;
  }
  mp->kind = static_cast<MatchPattern::Kind>(k);
  mp->span = r.span();
  mp->name = r.str();
  read_opt_type(mp->struct_type);
  const size_t en = r.count(max_vec_items, 3);
  if (r.failed) {
    return nullptr;
  }
  mp->entries.resize(en);
  for (size_t i = 0; i < en; ++i) {
    mp->entries[i].key = r.str();
    mp->entries[i].span = r.span();
    if (r.b()) {
      mp->entries[i].sub = read_match_pattern();
      if (r.failed) {
        return nullptr;
      }
    }
  }
  const size_t vn = r.count(max_vec_items, 3);
  if (r.failed) {
    return nullptr;
  }
  mp->values.resize(vn);
  for (size_t i = 0; i < vn; ++i) {
    read_match_value_pattern(mp->values[i]);
    if (r.failed) {
      return nullptr;
    }
  }
  mp->bool_val = r.b();
  mp->arity = static_cast<size_t>(r.varu());
  mp->rest = r.b();
  return mp;
}

void AstReader::read_match_arm(MatchArm& arm) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  arm.span = r.span();
  arm.variant = r.str();
  auto read_strs = [&](std::vector<std::string>& v) {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    v.resize(n);
    for (size_t i = 0; i < n; ++i) {
      v[i] = r.str();
    }
  };
  read_strs(arm.fields);
  read_strs(arm.bindings);
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    arm.field_indices.resize(n);
    for (size_t i = 0; i < n; ++i) {
      arm.field_indices[i] = static_cast<size_t>(r.varu());
    }
  }
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    arm.symbols.resize(n);
    for (size_t i = 0; i < n; ++i) {
      arm.symbols[i] = static_cast<int>(r.vari());
    }
  }
  {
    const size_t n = r.count(max_vec_items, 3);
    if (r.failed) {
      return;
    }
    arm.types.resize(n);
    for (size_t i = 0; i < n; ++i) {
      read_type(arm.types[i], false);
    }
  }
  arm.variant_index = static_cast<size_t>(r.varu());
  const uint8_t flags = r.u8();
  arm.wildcard = (flags & (1u << 0)) != 0;
  arm.terminates = (flags & (1u << 1)) != 0;
  arm.positional = (flags & (1u << 2)) != 0;
  arm.is_struct_pattern = (flags & (1u << 3)) != 0;
  {
    const size_t n = r.count(max_vec_items, 3);
    if (r.failed) {
      return;
    }
    arm.values.resize(n);
    for (size_t i = 0; i < n; ++i) {
      read_match_value_pattern(arm.values[i]);
    }
  }
  if (r.b()) {
    arm.pattern = read_match_pattern();
    if (r.failed) {
      return;
    }
  }
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    arm.payload_patterns.resize(n);
    for (size_t i = 0; i < n; ++i) {
      if (r.b()) {
        arm.payload_patterns[i] = read_match_pattern();
        if (r.failed) {
          return;
        }
      }
    }
  }
  arm.or_group = static_cast<uint32_t>(r.varu());
  {
    const size_t altn = r.count(max_vec_items, 4);
    if (r.failed) {
      return;
    }
    arm.alternatives.resize(altn);
    for (size_t i = 0; i < altn; ++i) {
      auto& alt = arm.alternatives[i];
      alt.span = r.span();
      alt.variant = r.str();
      read_strs(alt.fields);
      read_strs(alt.bindings);
      const size_t apn = r.count(max_vec_items, 1);
      if (r.failed) {
        return;
      }
      alt.payload_patterns.resize(apn);
      for (size_t j = 0; j < apn; ++j) {
        if (r.b()) {
          alt.payload_patterns[j] = read_match_pattern();
          if (r.failed) {
            return;
          }
        }
      }
      alt.positional = r.b();
      if (r.failed) {
        return;
      }
    }
  }
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    arm.field_paths.resize(n);
    for (size_t i = 0; i < n; ++i) {
      const size_t pn = r.count(max_vec_items, 1);
      if (r.failed) {
        return;
      }
      arm.field_paths[i].resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        arm.field_paths[i][j] = static_cast<size_t>(r.varu());
      }
    }
  }
  {
    const size_t n = r.count(max_vec_items, 4);
    if (r.failed) {
      return;
    }
    arm.field_tests.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& ft = arm.field_tests[i];
      const size_t pn = r.count(max_vec_items, 1);
      if (r.failed) {
        return;
      }
      ft.path.resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        ft.path[j] = static_cast<size_t>(r.varu());
      }
      const size_t rn = r.count(max_vec_items, 2);
      if (r.failed) {
        return;
      }
      ft.ranges.resize(rn);
      for (size_t j = 0; j < rn; ++j) {
        ft.ranges[j].low = r.wide();
        ft.ranges[j].high = r.wide();
      }
      read_type(ft.type, false);
      ft.is_bool = r.b();
      ft.bool_val = r.b();
      ft.span = r.span();
      ft.is_tag = r.b();
      ft.tag = static_cast<size_t>(r.varu());
    }
  }
  {
    const size_t n = r.count(max_vec_items, 3);
    if (r.failed) {
      return;
    }
    arm.drop_paths.resize(n);
    for (size_t i = 0; i < n; ++i) {
      const size_t pn = r.count(max_vec_items, 1);
      if (r.failed) {
        return;
      }
      arm.drop_paths[i].first.resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        arm.drop_paths[i].first[j] = static_cast<size_t>(r.varu());
      }
      read_type(arm.drop_paths[i].second, false);
    }
  }
  arm.guard = read_opt_expr();
  arm.expr = read_opt_expr();
  arm.body = read_opt_stmt();
  read_target_preds(arm.target_conditions);
}

void AstReader::read_expr(Expr& e) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  const uint8_t k = r.u8();
  const uint8_t lit = r.u8();
  if (r.failed || k > static_cast<uint8_t>(Expr::PointerMethod) ||
      lit > static_cast<uint8_t>(Expr::Literal::DirEntries)) {
    r.fail();
    return;
  }
  e.kind = static_cast<Expr::Kind>(k);
  e.literal = static_cast<Expr::Literal>(lit);
  e.span = r.span();
  e.text = r.str();
  const uint32_t flags = static_cast<uint32_t>(r.varu());
  const uint16_t ext = r.u16();
  if (r.failed) {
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

  read_type(e.type, false);
  if (ext & (1u << 0)) {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    e.args.resize(n);
    for (size_t i = 0; i < n; ++i) {
      e.args[i] = read_opt_expr();
      if (r.failed) {
        return;
      }
    }
  }
  if (ext & (1u << 1)) {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    e.arms.resize(n);
    for (size_t i = 0; i < n; ++i) {
      if (r.b()) {
        e.arms[i] = make_match_arm();
        read_match_arm(*e.arms[i]);
        if (r.failed) {
          return;
        }
      }
    }
  }
  if (ext & (1u << 2)) {
    AstArenaPauseGuard pause;
    auto c = std::make_shared<Expr>();
    read_expr(*c);
    e.count = std::move(c);
  }
  if (ext & (1u << 3)) {
    Type ct;
    read_type(ct, false);
    e.cast_type = std::move(ct);
  }
  if (ext & (1u << 4)) {
    e.constant = r.wide();
  }
  if (ext & (1u << 5)) {
    e.floating_constant = r.f64();
  }
  if (ext & (1u << 6)) {
    e.symbol = static_cast<int>(r.vari());
    e.dyn_slot = static_cast<int>(r.vari());
    e.wrap = static_cast<int>(r.vari());
  }
  if (ext & (1u << 7)) {
    e.link_name = r.str();
  }
  if (ext & (1u << 8)) {
    e.type_args = read_type_args();
  }

  StdSnapshotUnitFixups::ExprPtrFixup efix;
  efix.expr = &e;
  bool need_efix = false;
  if (ext & (1u << 9)) {
    auto ic = read_instance_call_raw();
    if (fixups) {
      efix.instance_call = std::move(ic);
      need_efix = true;
    } else if (live_by_mod && live_program) {
      auto made = std::make_shared<InstanceCall>();
      made->generic = resolve_fn(ic.first);
      if (!made->generic) {
        r.fail();
        return;
      }
      made->args = std::move(ic.second);
      e.instance_call = std::move(made);
    }
  }
  if (ext & (1u << 10)) {
    auto bi = read_iface_ref();
    auto di = read_iface_ref();
    if (!bi.module_name.empty()) {
      if (fixups) {
        efix.bound_iface = std::move(bi);
        need_efix = true;
      } else {
        e.bound_interface = resolve_iface(bi).second;
        if (!e.bound_interface) {
          r.fail();
          return;
        }
      }
    }
    if (!di.module_name.empty()) {
      if (fixups) {
        efix.dyn_iface = std::move(di);
        need_efix = true;
      } else {
        e.dyn_interface = resolve_iface(di).second;
        if (!e.dyn_interface) {
          r.fail();
          return;
        }
      }
    }
    if (r.b()) {
      const size_t n = r.count(max_vec_items, 1);
      if (r.failed) {
        return;
      }
      if (fixups) {
        efix.has_dyn_slot_calls = true;
        efix.dyn_slot_calls.resize(n);
        for (size_t i = 0; i < n; ++i) {
          if (r.b()) {
            efix.dyn_slot_calls[i] = read_instance_call_raw();
          }
        }
        need_efix = true;
      } else {
        auto vec = std::make_shared<
            std::vector<std::shared_ptr<const InstanceCall>>>();
        vec->resize(n);
        for (size_t i = 0; i < n; ++i) {
          if (r.b()) {
            auto ic = read_instance_call_raw();
            auto made = std::make_shared<InstanceCall>();
            made->generic = resolve_fn(ic.first);
            if (!made->generic) {
              r.fail();
              return;
            }
            made->args = std::move(ic.second);
            (*vec)[i] = std::move(made);
          }
        }
        e.dyn_slot_calls = std::move(vec);
      }
    }
    if (r.b()) {
      const size_t n = r.count(max_vec_items, 3);
      if (r.failed) {
        return;
      }
      auto ba = std::make_shared<std::vector<Type>>();
      ba->resize(n);
      for (size_t i = 0; i < n; ++i) {
        read_type((*ba)[i], false);
      }
      e.bound_arguments = std::move(ba);
    }
  }
  if (need_efix && fixups) {
    fixups->expr_ptrs.push_back(std::move(efix));
  }
  if (ext & (1u << 11)) {
    if (r.b()) {
      e.borrow_source = static_cast<size_t>(r.varu());
    }
    const size_t bfn = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    e.borrow_field.resize(bfn);
    for (size_t i = 0; i < bfn; ++i) {
      e.borrow_field[i] = static_cast<size_t>(r.varu());
    }
    if (r.b()) {
      const size_t bmn = r.count(max_vec_items, 1);
      if (r.failed) {
        return;
      }
      auto bm = std::make_shared<std::vector<size_t>>();
      bm->resize(bmn);
      for (size_t i = 0; i < bmn; ++i) {
        (*bm)[i] = static_cast<size_t>(r.varu());
      }
      e.borrow_sources_more = std::move(bm);
    }
    e.store_into = read_store_plan();
  }
  if (ext & (1u << 12)) {
    e.packed_align = r.varu();
    e.bit_width = r.varu();
    e.tree_depth = static_cast<size_t>(r.varu());
    e.module_segments = static_cast<size_t>(r.varu());
  }
  if (ext & (1u << 13)) {
    const size_t fnn = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    e.field_names.resize(fnn);
    for (size_t i = 0; i < fnn; ++i) {
      e.field_names[i] = r.str();
    }
    const size_t fin = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    e.field_indices.resize(fin);
    for (size_t i = 0; i < fin; ++i) {
      e.field_indices[i] = static_cast<size_t>(r.varu());
    }
  }
}

S AstReader::read_opt_stmt() {
  if (!r.b()) {
    return nullptr;
  }
  auto s = make_stmt();
  read_stmt(*s);
  if (r.failed) {
    return nullptr;
  }
  return s;
}

void AstReader::read_stmt(Stmt& s) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  const uint8_t k = r.u8();
  if (r.failed || k > static_cast<uint8_t>(Stmt::ConstFor)) {
    r.fail();
    return;
  }
  s.kind = static_cast<Stmt::Kind>(k);
  const uint16_t flags = r.u16();
  if (r.failed) {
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
  s.span = r.span();
  s.symbol = static_cast<int>(r.vari());
  s.loop_depth = static_cast<int>(r.vari());
  s.name = r.str();
  if (flags & (1u << 13)) {
    s.op = r.str();
    s.label = r.str();
  }
  if (flags & (1u << 10)) {
    auto d = std::make_shared<Stmt::Destructure>();
    read_type(d->type, false);
    const size_t fn = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    d->fields.resize(fn);
    for (size_t i = 0; i < fn; ++i) {
      d->fields[i] = r.str();
    }
    const size_t nn = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    d->names.resize(nn);
    for (size_t i = 0; i < nn; ++i) {
      d->names[i] = r.str();
    }
    const size_t sn = r.count(max_vec_items, 2);
    if (r.failed) {
      return;
    }
    d->spans.resize(sn);
    for (size_t i = 0; i < sn; ++i) {
      d->spans[i] = r.span();
    }
    const size_t in = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    d->indices.resize(in);
    for (size_t i = 0; i < in; ++i) {
      d->indices[i] = static_cast<size_t>(r.varu());
    }
    d->arity = static_cast<size_t>(r.varu());
    d->rest = r.b();
    d->tuple = r.b();
    d->allow_ref = r.b();
    s.destructure = std::move(d);
  }
  if (flags & (1u << 11)) {
    auto cf = std::make_shared<Stmt::ConstForInfo>();
    const uint8_t ck = r.u8();
    if (ck > static_cast<uint8_t>(Stmt::ConstForInfo::Kind::MethodSig)) {
      r.fail();
      return;
    }
    cf->kind = static_cast<Stmt::ConstForInfo::Kind>(ck);
    cf->var_name = r.str();
    cf->var_span = r.span();
    cf->param_name = r.str();
    read_generic_params(cf->bounds);
    const size_t pn = r.count(max_vec_items, 3);
    if (r.failed) {
      return;
    }
    cf->prefix_types.resize(pn);
    for (size_t i = 0; i < pn; ++i) {
      read_type(cf->prefix_types[i], false);
    }
    read_type(cf->target_type, false);
    read_type(cf->field_type, false);
    cf->parent_variant_symbol = static_cast<int>(r.vari());
    s.const_for = std::move(cf);
  }
  if (flags & (1u << 12)) {
    Type at;
    read_type(at, false);
    s.annotation = std::move(at);
  }
  read_type(s.type, false);
  s.expr = read_opt_expr();
  s.condition = read_opt_expr();
  s.place = read_opt_expr();
  const size_t stn = r.count(max_vec_items, 1);
  if (r.failed) {
    return;
  }
  s.statements.resize(stn);
  for (size_t i = 0; i < stn; ++i) {
    s.statements[i] = read_opt_stmt();
    if (r.failed) {
      return;
    }
  }
  s.body = read_opt_stmt();
  s.otherwise = read_opt_stmt();
  s.init = read_opt_stmt();
  s.increment = read_opt_stmt();
}

void AstReader::read_receiver_view(ReceiverView& rv) {
  rv.active = r.b();
  const size_t n = r.count(max_vec_items, 3);
  if (r.failed) {
    return;
  }
  rv.entries.resize(n);
  for (size_t i = 0; i < n; ++i) {
    auto& e = rv.entries[i];
    const size_t fn = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    e.field_names.resize(fn);
    for (size_t j = 0; j < fn; ++j) {
      e.field_names[j] = r.str();
    }
    const size_t fi = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    e.field_indices.resize(fi);
    for (size_t j = 0; j < fi; ++j) {
      e.field_indices[j] = static_cast<size_t>(r.varu());
    }
    e.exclusive = r.b();
    e.span = r.span();
  }
}

void AstReader::read_function(Function& f, bool as_poll) {
  f.name = r.str();
  f.link_name = r.str();
  read_builtin_anns(f.annotations);
  read_user_anns(f.user_annotations);
  f.inline_hint = r.str();
  f.destructor_target = r.str();
  f.borrow_from = r.str();
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    f.borrow_from_fields.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.borrow_from_fields[i] = r.str();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    f.borrow_field.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.borrow_field[i] = static_cast<size_t>(r.varu());
    }
  }
  const uint8_t abi = r.u8();
  if (abi > static_cast<uint8_t>(Abi::VectorCall)) {
    r.fail();
    return;
  }
  f.abi = static_cast<Abi>(abi);
  f.dyn_slot = static_cast<int>(r.vari());
  if (r.b()) {
    f.borrow_source = static_cast<size_t>(r.varu());
  }
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    f.borrow_from_more.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.borrow_from_more[i] = r.str();
    }
  }
  if (r.b()) {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    auto bsm = std::make_shared<std::vector<size_t>>();
    bsm->resize(n);
    for (size_t i = 0; i < n; ++i) {
      (*bsm)[i] = static_cast<size_t>(r.varu());
    }
    f.borrow_sources_more = std::move(bsm);
  }
  f.receiver_view_span = r.span();
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    f.receiver_view_entries.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.receiver_view_entries[i] = r.str();
    }
  }
  read_receiver_view(f.exported_receiver_view);
  read_receiver_view(f.inferred_receiver_view);
  f.span = r.span();
  const uint64_t flags = r.varu();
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
    r.fail();  // a poll is not an async fn; bit 41 (retired generator flag) is
               // never emitted
    return;
  }
  const uint8_t cabi = r.u8();
  if (cabi > static_cast<uint8_t>(Function::CAbi::Local)) {
    r.fail();
    return;
  }
  f.c_abi = static_cast<Function::CAbi>(cabi);
  f.store_into = read_store_plan();
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    f.target_features.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.target_features[i] = r.str();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    f.inherited_target_features.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.inherited_target_features[i] = r.str();
    }
  }
  read_generic_params(f.generics);
  read_generic_params(f.owner_bounds);
  f.owner_bounds_span = r.span();
  f.owner_generics = static_cast<size_t>(r.varu());
  read_opt_type(f.method_type);
  if (r.b()) {
    f.conformance_statement = static_cast<size_t>(r.varu());
  }
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    f.also_implements.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.also_implements[i] = static_cast<size_t>(r.varu());
    }
  }
  read_opt_type(f.receiver_path);
  read_opt_type(f.conformance_qualifier);
  auto bi = read_iface_ref();
  auto di = read_iface_ref();
  auto dt = read_fn_ref();
  if (!bi.module_name.empty() || !di.module_name.empty() || dt.kind != 0) {
    if (fixups) {
      fixups->fn_ptrs.push_back(
          {&f, std::move(bi), std::move(di), std::move(dt)});
    } else {
      if (!bi.module_name.empty()) {
        f.bound_interface = resolve_iface(bi).second;
        if (!f.bound_interface) {
          r.fail();
          return;
        }
      }
      if (!di.module_name.empty()) {
        f.dyn_interface = resolve_iface(di).second;
        if (!f.dyn_interface) {
          r.fail();
          return;
        }
      }
      if (dt.kind != 0) {
        f.default_template = resolve_fn(dt);
        if (!f.default_template) {
          r.fail();
          return;
        }
      }
    }
  }
  if (r.b()) {
    const size_t n = r.count(max_vec_items, 3);
    if (r.failed) {
      return;
    }
    auto ba = std::make_shared<std::vector<Type>>();
    ba->resize(n);
    for (size_t i = 0; i < n; ++i) {
      read_type((*ba)[i], false);
    }
    f.bound_arguments = std::move(ba);
  }
  read_type(f.result, false);
  {
    const size_t n = r.count(max_vec_items, 5);
    if (r.failed) {
      return;
    }
    f.parameters.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& p = f.parameters[i];
      p.name = r.str();
      read_type(p.type, false);
      p.span = r.span();
      p.mutable_binding = r.b();
      p.symbol = static_cast<int>(r.vari());
      p.raw_address = r.b();
      p.params = r.b();
      p.pinning = r.b();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    f.replaces_parameters.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.replaces_parameters[i] = r.b();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 2);
    if (r.failed) {
      return;
    }
    f.replacement_spans.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.replacement_spans[i] = r.span();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 4);
    if (r.failed) {
      return;
    }
    f.replacement_calls.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& rc = f.replacement_calls[i];
      rc.callee = r.str();
      rc.callee_parameter = static_cast<size_t>(r.varu());
      rc.parameter = static_cast<size_t>(r.varu());
      rc.span = r.span();
    }
  }
  f.body = read_opt_stmt();
  if (f.infer_closure_result &&
      (!f.closure || !f.expression_body || as_poll || f.async_function ||
       !f.body || f.body->kind != Stmt::Block || f.body->statements.empty())) {
    r.fail();
    return;
  }
  f.lazy_body = r.span();
  read_target_preds(f.target_conditions);
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    f.closure_outer.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.closure_outer[i] = r.str();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    f.closure_moves.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.closure_moves[i] = r.str();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 3);
    if (r.failed) {
      return;
    }
    f.closure_captures.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& cap = f.closure_captures[i];
      cap.name = r.str();
      const uint8_t cflags = r.u8();
      cap.assigned = (cflags & (1u << 0)) != 0;
      cap.receiver = (cflags & (1u << 1)) != 0;
      cap.called = (cflags & (1u << 2)) != 0;
      cap.by_copy = (cflags & (1u << 3)) != 0;
      cap.written_through = (cflags & (1u << 4)) != 0;
      cap.moved = (cflags & (1u << 5)) != 0;
      cap.consumed = (cflags & (1u << 6)) != 0;
      cap.reborrow = r.u8();
      const size_t mn = r.count(max_vec_items, 1);
      if (r.failed) {
        return;
      }
      cap.methods.resize(mn);
      for (size_t j = 0; j < mn; ++j) {
        cap.methods[j] = r.str();
      }
      const size_t pn = r.count(max_vec_items, 2);
      if (r.failed) {
        return;
      }
      cap.passed.resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        cap.passed[j].first = r.str();
        cap.passed[j].second = static_cast<size_t>(r.varu());
      }
    }
  }
  {
    const size_t n = r.count(max_vec_items, 2);
    if (r.failed) {
      return;
    }
    f.partial_moves.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.partial_moves[i].first = static_cast<int>(r.vari());
      const size_t pn = r.count(max_vec_items, 1);
      if (r.failed) {
        return;
      }
      f.partial_moves[i].second.resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        f.partial_moves[i].second[j] = static_cast<size_t>(r.varu());
      }
    }
  }
  f.doc = r.span();
  f.test_name = r.str();
  f.test_panics = r.str();
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    f.test_tags.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.test_tags[i] = r.str();
    }
  }
  if (f.async_function && !as_poll) {
    // G5.0: the operation type (by name) + the inline poll; only unit blobs
    // carry module functions, so the pair always goes through the unit's
    // fixups.
    auto op = read_struct_ref();
    if (r.failed || op.env_name.empty() || !fixups) {
      r.fail();
      return;
    }
    auto poll = std::make_unique<Function>();
    read_function(*poll, true);
    if (r.failed) {
      return;
    }
    // Lowering reads poll(self, cx) by position.
    if (poll->parameters.size() < 2u) {
      r.fail();
      return;
    }
    fixups->async_fns.push_back({&f, std::move(op), std::move(poll)});
  }
}

void AstReader::read_field(Field& f) {
  f.name = r.str();
  read_type(f.type, false);
  f.span = r.span();
  f.public_symbol = r.b();
  f.package_only = r.b();
  f.doc = r.span();
  read_builtin_anns(f.annotations);
  read_user_anns(f.user_annotations);
  f.has_default = r.b();
}

void AstReader::read_structure(Structure& s, bool is_program_owned,
                               size_t struct_idx, Unit* fallback_std_unit) {
  auto dtor = read_fn_ref();
  if (dtor.kind != 0) {
    if (fixups) {
      fixups->struct_destructors.push_back({struct_idx, std::move(dtor)});
    } else {
      s.destructor = resolve_fn(dtor);
      if (!s.destructor) {
        r.fail();
        return;
      }
    }
  }
  auto gunit = read_unit_ref();
  if (!gunit.module_name.empty()) {
    if (fixups) {
      fixups->struct_generic_units.push_back({struct_idx, std::move(gunit)});
    } else {
      s.generic_unit = resolve_unit(gunit);
      if (!s.generic_unit && fallback_std_unit) {
        s.generic_unit = fallback_std_unit;
      }
      if (!s.generic_unit) {
        r.fail();
        return;
      }
    }
  } else if (!fixups && fallback_std_unit) {
    s.generic_unit = fallback_std_unit;
  }
  if (is_program_owned) {
    auto inst_of = read_struct_ref();
    if (!inst_of.module_name.empty()) {
      s.instance_of = resolve_struct(inst_of);
      if (!s.instance_of) {
        r.fail();
        return;
      }
    }
  }
  s.instance_depth = static_cast<size_t>(r.varu());
  auto cl = read_fn_ref();
  if (cl.kind != 0) {
    if (fixups) {
      fixups->struct_closures.push_back({struct_idx, std::move(cl)});
    } else {
      s.closure = resolve_fn(cl);
      if (!s.closure) {
        r.fail();
        return;
      }
    }
  }
  // G5.0: an operation type's async fn + frame. Only program-table entries
  // (`closure_environments`, resolved live) are operation types; a unit
  // structure naming one is corrupt. The async fn is a module fn (kind 1) that
  // is async.
  auto afn = read_fn_ref();
  if (afn.kind != 0) {
    if (fixups || afn.kind != 1) {
      r.fail();
      return;
    }
    s.async_fn = resolve_fn(afn);
    if (!s.async_fn || !s.async_fn->async_function) {
      r.fail();
      return;
    }
  }
  {
    const uint64_t states = r.varu();
    if (r.failed || states > max_vec_items) {
      r.fail();  // a state per await: bounded like any count, before narrowing
      return;
    }
    s.async_states = static_cast<size_t>(states);
  }
  {
    // Each slot is >= 3 bytes (three varints).
    const size_t n = r.count(max_vec_items, 3);
    if (r.failed) {
      return;
    }
    if ((n != 0 || s.async_states != 0) && !s.async_fn) {
      r.fail();
      return;
    }
    s.async_slots.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& slot = s.async_slots[i];
      // Range-check every wire integer before narrowing it (G5.0 review N5).
      const int64_t symbol = r.vari();
      const uint64_t value = r.varu();
      const uint64_t flag = r.varu();
      if (r.failed || symbol < std::numeric_limits<int>::min() ||
          symbol > std::numeric_limits<int>::max() || value >= max_vec_items ||
          flag > max_vec_items) {
        r.fail();
        return;
      }
      slot.symbol = static_cast<int>(symbol);
      slot.value = static_cast<size_t>(value);
      slot.flag = flag == 0 ? SIZE_MAX : static_cast<size_t>(flag - 1);
    }
  }
  s.span = r.span();
  s.doc = r.span();
  {
    const size_t n = r.count(max_vec_items, 4);
    if (r.failed) {
      return;
    }
    s.fields.resize(n);
    for (size_t i = 0; i < n; ++i) {
      read_field(s.fields[i]);
    }
  }
  // Lowering indexes the frame's fields by slot: every slot names a field, a
  // laid-out frame starts with its `$state` u32, and a drop flag is a bool
  // (G5.0). (A generic fn's template op is never laid out: no slots, fields =
  // its parameters.)
  if (!s.async_slots.empty() &&
      (s.fields.empty() || s.fields[0].name != "$state" ||
       !named_as(s.fields[0].type, "u32"))) {
    r.fail();
    return;
  }
  for (const auto& slot : s.async_slots) {
    if (slot.value == 0 || slot.value >= s.fields.size() ||
        (slot.flag != SIZE_MAX &&
         (slot.flag == 0 || slot.flag >= s.fields.size() ||
          !named_as(s.fields[slot.flag].type, "bool")))) {
      r.fail();
      return;
    }
  }
  read_generic_params(s.generics);
  {
    const size_t n = r.count(max_vec_items, 3);
    if (r.failed) {
      return;
    }
    s.written_fields.resize(n);
    for (size_t i = 0; i < n; ++i) {
      read_type(s.written_fields[i], false);
    }
  }
  {
    const size_t n = r.count(max_vec_items, 3);
    if (r.failed) {
      return;
    }
    s.instance_args.resize(n);
    for (size_t i = 0; i < n; ++i) {
      read_type(s.instance_args[i], false);
    }
  }
  read_target_preds(s.target_conditions);
  read_builtin_anns(s.annotations);
  read_user_anns(s.user_annotations);
  s.meta_annotation_targets = r.u8();
  {
    const size_t n = r.count(max_vec_items, 4);
    if (r.failed) {
      return;
    }
    s.c_enum_members.resize(n);
    for (size_t i = 0; i < n; ++i) {
      s.c_enum_members[i].name = r.str();
      s.c_enum_members[i].value = r.str();
      s.c_enum_members[i].span = r.span();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    s.linear_consumers.resize(n);
    for (size_t i = 0; i < n; ++i) {
      s.linear_consumers[i] = r.str();
    }
  }
  s.name = r.str();
  s.module_name = r.str();
  read_type(s.type, true);
  const uint32_t flags = static_cast<uint32_t>(r.varu());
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
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    v.resize(n);
    for (size_t i = 0; i < n; ++i) {
      v[i] = r.u8();
    }
  };
  read_u8_vec(s.share_needs);
  read_u8_vec(s.transfer_needs);
  read_u8_vec(s.reload_safe_needs);
  if (s.not_share) {
    s.not_share_span = r.span();
  }
  if (s.not_transfer) {
    s.not_transfer_span = r.span();
  }
  if (s.not_reload_safe) {
    s.not_reload_safe_span = r.span();
  }
  if (s.not_copy) {
    s.not_copy_span = r.span();
  }
  if (s.promised_copy) {
    s.promised_copy_span = r.span();
    read_u8_vec(s.copy_needs);
    if (!s.copy_needs.empty() && s.copy_needs.size() > s.generics.size()) {
      r.fail();
      return;
    }
  }
  if (s.promised_plain) {
    s.promised_plain_span = r.span();
    read_u8_vec(s.plain_needs);
    if (!s.plain_needs.empty() && s.plain_needs.size() > s.generics.size()) {
      r.fail();
      return;
    }
  }
  read_cap_formulas(s.cap_formulas, s.generics.size());
  s.snapshot_hydrated = true;
}

void AstReader::read_cap_formulas(CapFormulas& f, size_t param_count) {
  const bool valid = r.b();
  if (r.failed || !valid) {
    f = {};
    return;
  }
  const size_t node_count = r.count(max_vec_items, 4);
  if (r.failed || node_count < 2) {
    r.fail();
    return;
  }
  auto g = std::make_shared<CapFormulaGraph>();
  std::vector<uint32_t> local_to_id(node_count, 0);
  std::vector<uint32_t> depth(node_count, 0);
  local_to_id[0] = CapFormulaGraph::kFalse;
  local_to_id[1] = CapFormulaGraph::kTrue;
  for (size_t i = 2; i < node_count; ++i) {
    const uint8_t op = r.u8();
    const uint8_t prop = r.u8();
    const uint64_t param_idx = r.varu();
    const uint64_t lhs = r.varu();
    const uint64_t rhs = r.varu();
    if (r.failed || op <= static_cast<uint8_t>(CapFormulaNode::ConstTrue) ||
        op > static_cast<uint8_t>(CapFormulaNode::Or)) {
      r.fail();
      return;
    }
    const auto node_op = static_cast<CapFormulaNode::Op>(op);
    switch (node_op) {
      case CapFormulaNode::Param:
        if (param_idx >= param_count ||
            param_idx > std::numeric_limits<uint16_t>::max() ||
            prop >= kCapPropCount || lhs != 0 || rhs != 0) {
          r.fail();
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
          r.fail();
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
          r.fail();
          return;
        }
        local_to_id[i] =
            g->make_param_not_linear(static_cast<uint16_t>(param_idx));
        break;
      case CapFormulaNode::And:
        if (param_idx != 0 || prop != 0 || lhs >= i || rhs >= i) {
          r.fail();
          return;
        }
        depth[i] = 1 + std::max(depth[lhs], depth[rhs]);
        if (depth[i] > std_snapshot_max_depth) {
          r.fail();
          return;
        }
        local_to_id[i] = g->make_and(local_to_id[lhs], local_to_id[rhs]);
        break;
      case CapFormulaNode::Or:
        if (param_idx != 0 || prop != 0 || lhs >= i || rhs >= i) {
          r.fail();
          return;
        }
        depth[i] = 1 + std::max(depth[lhs], depth[rhs]);
        if (depth[i] > std_snapshot_max_depth) {
          r.fail();
          return;
        }
        local_to_id[i] = g->make_or(local_to_id[lhs], local_to_id[rhs]);
        break;
      default:
        r.fail();
        return;
    }
  }
  f.graph = g;
  for (size_t p = 0; p < kCapPropCount; ++p) {
    const uint64_t root = r.varu();
    if (r.failed || root >= node_count) {
      r.fail();
      f = {};
      return;
    }
    f.props[p] = local_to_id[root];
  }
  f.valid = true;
}

void AstReader::read_enumeration(Enumeration& e, bool is_program_owned,
                                 size_t enum_idx) {
  e.name = r.str();
  e.module_name = r.str();
  read_type(e.type, true);
  e.span = r.span();
  e.public_symbol = r.b();
  read_opt_type(e.repr_type);
  e.repr_span = r.span();
  {
    const size_t n = r.count(max_vec_items, 4);
    if (r.failed) {
      return;
    }
    e.variants.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& v = e.variants[i];
      v.name = r.str();
      v.span = r.span();
      const size_t fn = r.count(max_vec_items, 4);
      if (r.failed) {
        return;
      }
      v.fields.resize(fn);
      for (size_t j = 0; j < fn; ++j) {
        read_field(v.fields[j]);
      }
      v.doc = r.span();
      v.wraps = r.b();
      read_target_preds(v.target_conditions);
      v.inactive = r.b();
      read_user_anns(v.user_annotations);
      if (auto ex = [&] {
            AstArenaPauseGuard pause;
            return read_opt_expr();
          }()) {
        v.discriminant = to_shared_expr(std::move(ex));
      }
      v.has_discriminant = r.b();
      v.discriminant_value = r.wide();
    }
  }
  read_builtin_anns(e.annotations);
  read_user_anns(e.user_annotations);
  read_generic_params(e.generics);
  auto gunit = read_unit_ref();
  if (!gunit.module_name.empty()) {
    if (fixups) {
      fixups->enum_generic_units.push_back({enum_idx, std::move(gunit)});
    } else {
      e.generic_unit = resolve_unit(gunit);
      if (!e.generic_unit) {
        r.fail();
        return;
      }
    }
  }
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    e.written_fields.resize(n);
    for (size_t i = 0; i < n; ++i) {
      const size_t fn = r.count(max_vec_items, 3);
      if (r.failed) {
        return;
      }
      e.written_fields[i].resize(fn);
      for (size_t j = 0; j < fn; ++j) {
        read_type(e.written_fields[i][j], false);
      }
    }
  }
  if (is_program_owned) {
    auto inst_of = read_enum_ref();
    if (!inst_of.module_name.empty()) {
      e.instance_of = resolve_enum(inst_of);
      if (!e.instance_of) {
        r.fail();
        return;
      }
    }
  }
  {
    const size_t n = r.count(max_vec_items, 3);
    if (r.failed) {
      return;
    }
    e.instance_args.resize(n);
    for (size_t i = 0; i < n; ++i) {
      read_type(e.instance_args[i], false);
    }
  }
  e.instance_depth = static_cast<size_t>(r.varu());
  auto dtor = read_fn_ref();
  if (dtor.kind != 0) {
    if (fixups) {
      fixups->enum_destructors.push_back({enum_idx, std::move(dtor)});
    } else {
      e.destructor = resolve_fn(dtor);
      if (!e.destructor) {
        r.fail();
        return;
      }
    }
  }
  read_target_preds(e.target_conditions);
  const uint16_t flags = r.u16();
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
  e.import_phase = static_cast<int>(r.vari());
  e.reclaim = false;
  e.root_seen = false;
  e.post_check_only = false;
  e.doc = r.span();
  auto read_u8_vec = [&](std::vector<uint8_t>& v) {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    v.resize(n);
    for (size_t i = 0; i < n; ++i) {
      v[i] = r.u8();
    }
  };
  read_u8_vec(e.share_needs);
  read_u8_vec(e.transfer_needs);
  read_u8_vec(e.reload_safe_needs);
  if (e.not_share) {
    e.not_share_span = r.span();
  }
  if (e.not_transfer) {
    e.not_transfer_span = r.span();
  }
  if (e.not_reload_safe) {
    e.not_reload_safe_span = r.span();
  }
  if (e.not_copy) {
    e.not_copy_span = r.span();
  }
  if (e.promised_copy) {
    e.promised_copy_span = r.span();
    read_u8_vec(e.copy_needs);
    if (!e.copy_needs.empty() && e.copy_needs.size() > e.generics.size()) {
      r.fail();
      return;
    }
  }
  if (e.promised_plain) {
    e.promised_plain_span = r.span();
    read_u8_vec(e.plain_needs);
    if (!e.plain_needs.empty() && e.plain_needs.size() > e.generics.size()) {
      r.fail();
      return;
    }
  }
  read_cap_formulas(e.cap_formulas, e.generics.size());
  e.snapshot_hydrated = true;
}

void AstReader::read_assoc_type(AssociatedType& a) {
  a.name = r.str();
  read_opt_type(a.type);
  a.span = r.span();
  read_opt_type(a.resolved);
  a.ref = r.b();
  a.doc = r.span();
  a.head = static_cast<size_t>(r.varu());
  read_generic_params(a.bound);
  a.bound_resolved = r.b();
}

void AstReader::read_assoc_const(AssociatedConst& c) {
  c.name = r.str();
  read_type(c.type, false);
  c.span = r.span();
  c.doc = r.span();
  c.head = static_cast<size_t>(r.varu());
  read_opt_type(c.resolved);
}

void AstReader::read_unit_blob(Module& m, std::vector<Span>& inactive_spans) {
  m.name = r.str();
  m.doc = r.span();
  m.inactive = r.b();
  read_target_preds(m.target_conditions);
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    m.condition_inputs.resize(n);
    for (size_t i = 0; i < n; ++i) {
      m.condition_inputs[i] = r.str();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 2);
    if (r.failed) {
      return;
    }
    inactive_spans.resize(n);
    for (size_t i = 0; i < n; ++i) {
      inactive_spans[i] = r.span();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    if (fixups) {
      fixups->implicit_import_modules.resize(n);
      for (size_t i = 0; i < n; ++i) {
        fixups->implicit_import_modules[i] = r.str();
      }
    } else {
      for (size_t i = 0; i < n; ++i) {
        (void)r.str();
      }
    }
  }
  {
    const size_t n = r.count(max_vec_items, 4);
    if (r.failed) {
      return;
    }
    m.imports.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& imp = m.imports[i];
      imp.path = r.str();
      imp.alias = r.str();
      imp.span = r.span();
      read_target_preds(imp.target_conditions);
      imp.public_symbol = r.b();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 3);
    if (r.failed) {
      return;
    }
    m.std_only.resize(n);
    for (size_t i = 0; i < n; ++i) {
      m.std_only[i].first = r.str();
      m.std_only[i].second = r.span();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 3);
    if (r.failed) {
      return;
    }
    m.pkg_only.resize(n);
    for (size_t i = 0; i < n; ++i) {
      m.pkg_only[i].first = r.str();
      m.pkg_only[i].second = r.span();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 8);
    if (r.failed) {
      return;
    }
    m.structures.resize(n);
    for (size_t i = 0; i < n; ++i) {
      read_structure(m.structures[i], false, i);
      if (r.failed) {
        return;
      }
    }
  }
  {
    const size_t n = r.count(max_vec_items, 8);
    if (r.failed) {
      return;
    }
    m.enumerations.resize(n);
    for (size_t i = 0; i < n; ++i) {
      read_enumeration(m.enumerations[i], false, i);
      if (r.failed) {
        return;
      }
    }
  }
  {
    const size_t n = r.count(max_vec_items, 8);
    if (r.failed) {
      return;
    }
    m.interfaces.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& iface = m.interfaces[i];
      iface.name = r.str();
      iface.module_name = r.str();
      iface.span = r.span();
      iface.public_symbol = r.b();
      read_generic_params(iface.generics);
      const size_t rn = r.count(max_vec_items, 8);
      if (r.failed) {
        return;
      }
      iface.requirements.resize(rn);
      for (size_t j = 0; j < rn; ++j) {
        read_function(iface.requirements[j]);
        if (r.failed) {
          return;
        }
      }
      const size_t tn = r.count(max_vec_items, 4);
      if (r.failed) {
        return;
      }
      iface.types.resize(tn);
      for (size_t j = 0; j < tn; ++j) {
        read_assoc_type(iface.types[j]);
        if (r.failed) {
          return;
        }
      }
      const size_t cn = r.count(max_vec_items, 4);
      if (r.failed) {
        return;
      }
      iface.constants.resize(cn);
      for (size_t j = 0; j < cn; ++j) {
        read_assoc_const(iface.constants[j]);
        if (r.failed) {
          return;
        }
      }
      read_target_preds(iface.target_conditions);
      iface.poisoned = r.b();
      iface.placeholder = r.b();
      iface.unsafe_interface = r.b();
      iface.doc = r.span();
      read_builtin_anns(iface.annotations);
    }
  }
  {
    const size_t n = r.count(max_vec_items, 8);
    if (r.failed) {
      return;
    }
    m.functions.resize(n);
    for (size_t i = 0; i < n; ++i) {
      read_function(m.functions[i]);
      if (r.failed) {
        return;
      }
    }
  }
  {
    const size_t n = r.count(max_vec_items, 1);
    if (r.failed) {
      return;
    }
    m.synthesized_methods.resize(n);
    for (size_t i = 0; i < n; ++i) {
      if (r.b()) {
        m.synthesized_methods[i] = std::make_unique<Function>();
        read_function(*m.synthesized_methods[i]);
        if (r.failed) {
          return;
        }
      }
    }
  }
  {
    const size_t n = r.count(max_vec_items, 8);
    if (r.failed) {
      return;
    }
    m.constants.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& c = m.constants[i];
      c.name = r.str();
      c.link_name = r.str();
      read_type(c.type, false);
      c.expr = read_opt_expr();
      c.span = r.span();
      c.public_symbol = r.b();
      c.symbol = static_cast<int>(r.vari());
      read_target_preds(c.target_conditions);
      c.poisoned = r.b();
      c.placeholder = r.b();
      c.late = r.b();
      c.doc = r.span();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 8);
    if (r.failed) {
      return;
    }
    m.aliases.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& al = m.aliases[i];
      al.name = r.str();
      read_type(al.target, false);
      al.span = r.span();
      al.public_symbol = r.b();
      read_target_preds(al.target_conditions);
      read_generic_params(al.generics);
      read_opt_type(al.resolved);
      al.active = r.b();
      al.level = static_cast<size_t>(r.varu());
      al.depth = static_cast<size_t>(r.varu());
      al.result_positions = static_cast<size_t>(r.varu());
      al.poisoned = r.b();
      al.placeholder = r.b();
      al.doc = r.span();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 8);
    if (r.failed) {
      return;
    }
    m.globals.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& g = m.globals[i];
      g.name = r.str();
      g.span = r.span();
      read_opt_type(g.annotation);
      g.initializer = read_opt_expr();
      read_type(g.type, false);
      g.link_name = r.str();
      read_target_preds(g.target_conditions);
      read_builtin_anns(g.annotations);
      read_user_anns(g.user_annotations);
      g.meta_annotation_targets = r.u8();
      g.doc = r.span();
      const uint16_t gflags = r.u16();
      g.mutable_binding = (gflags & (1u << 0)) != 0;
      g.public_symbol = (gflags & (1u << 1)) != 0;
      g.c_extern = (gflags & (1u << 2)) != 0;
      g.dllimport = (gflags & (1u << 3)) != 0;
      g.poisoned = (gflags & (1u << 4)) != 0;
      g.is_static = (gflags & (1u << 5)) != 0;
      g.writable = (gflags & (1u << 6)) != 0;
      g.per_thread = (gflags & (1u << 7)) != 0;
      g.size = r.varu();
      g.align = r.varu();
      g.image = r.raw_str();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 8);
    if (r.failed) {
      return;
    }
    m.statement_records.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& sr = m.statement_records[i];
      read_type(sr.interface_type, false);
      read_type(sr.target, false);
      sr.span = r.span();
      sr.interface_span = r.span();
      sr.target_span = r.span();
      const size_t tn = r.count(max_vec_items, 4);
      if (r.failed) {
        return;
      }
      sr.types.resize(tn);
      for (size_t j = 0; j < tn; ++j) {
        read_assoc_type(sr.types[j]);
      }
      read_target_preds(sr.target_conditions);
      read_generic_params(sr.statement_generics);
      read_opt_type(sr.resolved_target);
      sr.poisoned = r.b();
      sr.unsafe_marker = r.b();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 8);
    if (r.failed) {
      return;
    }
    m.conformances.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& cd = m.conformances[i];
      read_type(cd.interface_type, false);
      read_type(cd.target, false);
      cd.span = r.span();
      cd.interface_span = r.span();
      cd.target_span = r.span();
      cd.unsafe_marker = r.b();
      cd.negated = r.b();
      cd.statement_span = r.span();
      cd.statement = r.b();
      read_target_preds(cd.target_conditions);
      read_generic_params(cd.statement_generics);
      cd.doc = r.span();
      read_opt_type(cd.resolved_target);
      if (r.b()) {
        cd.statement_record = static_cast<size_t>(r.varu());
      }
      if (r.b()) {
        cd.owner = static_cast<size_t>(r.varu());
      }
      cd.owner_enumeration = r.b();
      cd.poisoned = r.b();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 8);
    if (r.failed) {
      return;
    }
    m.associated_definitions.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& ad = m.associated_definitions[i];
      read_type(ad.owner, false);
      read_opt_type(ad.interface);
      ad.name = r.str();
      read_type(ad.type, false);
      ad.span = r.span();
      read_target_preds(ad.target_conditions);
      read_opt_type(ad.resolved);
      ad.statement = r.b();
      ad.poisoned = r.b();
    }
  }
  {
    const size_t n = r.count(max_vec_items, 4);
    if (r.failed) {
      return;
    }
    m.explicit_owner_args.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& eo = m.explicit_owner_args[i];
      eo.owner = r.str();
      eo.suggestion = r.str();
      eo.span = r.span();
      const size_t rn = r.count(max_vec_items, 1);
      if (r.failed) {
        return;
      }
      eo.respell.resize(rn);
      for (size_t j = 0; j < rn; ++j) {
        eo.respell[j] = r.str();
      }
    }
  }
  {
    const size_t n = r.count(max_vec_items, 3);
    if (r.failed) {
      return;
    }
    m.static_asserts.resize(n);
    for (size_t i = 0; i < n; ++i) {
      m.static_asserts[i].expr = read_opt_expr();
      m.static_asserts[i].span = r.span();
      read_target_preds(m.static_asserts[i].target_conditions);
    }
  }
}

}  // namespace crux::snapshot_internal
