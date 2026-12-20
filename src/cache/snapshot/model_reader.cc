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
#include "cache/snapshot/ModelReaderInternal.hpp"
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
